#pragma once
// Native 100% GPU-resident Post-WH DFT-Grid Sparse ECA-CD
// (Colone et al., IEEE TAES — Doppler-Expanded Basis).
// Included inside namespace blah2::(anon) from GpuResidentFrame.private.h.
// Zero GPU->CPU readbacks and zero extra queue submits per CPI.
// Exact formula parity with src/process/clutter/SlidingEca.cpp SparseEcaCd::cancel:
//   1. Exact per-sample modulated overlap-save FFT cross-correlation corrS[d][u]
//      (and symmetry-reduced corrR[q][±v] for large N).
//   2. GPU median ridge gating & top-K distant lag selection (excluding static 0 Hz),
//      using float-float norm accumulation rounded to FP32 (matching CPU float path).
//   3. Float-float Hermitian Gram matrix A (with exact finite-support edge correction
//      for FFT mode) and RHS b assembly (exact direct for small N).
//   4. Parallel single-workgroup float-float Hermitian Cholesky solve with diagonal loading.
//   5. Coalesced subtraction into scratch with exact per-sample DFT phasors & atomic
//      fail-closed commit (surv is never modified on rejection — bitwise preserved).

namespace gpu_sparse_eca_cd {

struct Config {
  static constexpr uint32_t kMaxLags = 32u;
  static constexpr uint32_t kMaxDopplerHalfSpanBins = 4u;
  static constexpr int32_t kMaxAbsLag = 65536;

  bool enabled = false;
  int32_t minLag = 9;
  int32_t maxLag = 400;
  uint32_t maxLags = 16u;
  uint32_t dopplerHalfSpanBins = 2u;
  double diagonalLoading = 1e-3;
  double minRidgeToMedianRatio = 4.0;
  std::vector<int32_t> explicitLags;

  void validate() const {
    if (explicitLags.empty()) {
      if (minLag > maxLag)
        throw std::invalid_argument("Sparse ECA-CD minLag must not exceed maxLag");
      if (std::abs(int64_t(minLag)) > kMaxAbsLag || std::abs(int64_t(maxLag)) > kMaxAbsLag)
        throw std::invalid_argument("Sparse ECA-CD lag magnitude exceeds supported bound");
      if (maxLags == 0u || maxLags > kMaxLags)
        throw std::invalid_argument("Sparse ECA-CD maxLags must be between 1 and 32");
    } else {
      if (explicitLags.size() > kMaxLags)
        throw std::invalid_argument("Sparse ECA-CD explicitLags count must not exceed 32");
      for (size_t i = 0; i < explicitLags.size(); ++i) {
        if (std::abs(int64_t(explicitLags[i])) > kMaxAbsLag)
          throw std::invalid_argument("Sparse ECA-CD explicit lag magnitude exceeds supported bound");
        for (size_t j = i + 1; j < explicitLags.size(); ++j) {
          if (explicitLags[i] == explicitLags[j])
            throw std::invalid_argument("Sparse ECA-CD explicitLags must not contain duplicates");
        }
      }
    }
    if (dopplerHalfSpanBins == 0u || dopplerHalfSpanBins > kMaxDopplerHalfSpanBins)
      throw std::invalid_argument("Sparse ECA-CD dopplerHalfSpanBins must be between 1 and 4");
    if (!std::isfinite(diagonalLoading) || diagonalLoading < 0.0 || diagonalLoading > 1.0)
      throw std::invalid_argument("Sparse ECA-CD diagonalLoading must be finite in [0, 1]");
    if (!std::isfinite(minRidgeToMedianRatio) || minRidgeToMedianRatio < 0.0)
      throw std::invalid_argument("Sparse ECA-CD minRidgeToMedianRatio must be finite and >= 0");
  }
};

struct FaultInjection {
  bool failEarlySelectShader = false;
  bool failEarlySelectRetainABind = false;
  bool failPipelineStatsQueryPool = false;
  bool failTimestampQueryPool = false;
  bool failPostQueryPoolInit = false;
};

class Stage {
public:
  using FaultInjection = gpu_sparse_eca_cd::FaultInjection;
  struct FftPush {
    uint32_t count, mode, samples, fftSize, hop, padLeft, firstBlock, blockCount;
    uint32_t halfSpan, useFftGram, invFftBits, refOffset, dopplerIdx;
    uint32_t row0 = 0u, row1 = 0u, aBase = 0u;
  };
  struct AssemblePush {
    uint32_t count, mode, samples, fftSize, halfSpan, maxLags, spanCount, minRatioBits;
    int32_t effMinLag;
    uint32_t maxTriSize, refOffset, unused1;
  };
  struct CholPush {
    uint32_t count, maxBasis, diagLoadBits, unused0, unused1, unused2, unused3, unused4;
  };
  struct ApplyPush {
    uint32_t count, mode, samples, halfSpan, groups, refOffset, unused1, unused2;
  };

  struct SubstepTiming {
    bool tsValid = false;
    bool kValid = false;
    uint32_t selectedK = 0u;
    bool solvedOk = false;
    bool rollback = false;
    uint64_t packRefNs = 0u;
    uint64_t packBcNs = 0u;
    uint64_t fftFwdNs = 0u;
    uint64_t xspecAccNs = 0u;
    uint64_t corrIfftNs = 0u;
    uint64_t rankSelectNs = 0u;
    uint64_t gramRhsNs = 0u;
    uint64_t solveNs = 0u;
    uint64_t subtractNs = 0u;
    uint64_t totalNs = 0u;
    std::array<int32_t, Config::kMaxLags> selectedLags{};
    float medianEnergy = 0.0f;
    float maxLagEnergy = 0.0f;
    float minPickedEnergy = 0.0f;
    float thresholdEnergy = 0.0f;
    float ridgeToMedianMax = 0.0f;
    float ridgeToMedianMinPicked = 0.0f;
    bool earlySelectActive = false;
    bool earlyRetainA = false;
    bool deferredWitnessValid = false;
    uint32_t deferredPackDispatches = 0u;
    uint32_t deferredScatterDispatches = 0u;
    bool deferredInvocationsValid = false;
    uint64_t deferredComputeInvocations = 0u;
  };

  static std::string fftPackAccumShaderSource(bool packedReference = false,
                                              bool batchBc = false,
                                              bool earlySelect = false, bool earlyVerify = false) {
    return std::string("#version 450\n") +
      (batchBc ? "#define BATCH_BC 1\n" : "") +
      (earlySelect ? "#define EARLY_SELECT 1\n" : "") +
      ((earlySelect && earlyVerify) ? "#define EARLY_VERIFY 1\n" : "") +
      (packedReference ? "#define PACKED_REFERENCE 1\n" : "") + float_float::glsl + R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Ref { uvec4 refBuf[]; };
#ifdef PACKED_REFERENCE
layout(binding=1) buffer Surv { vec2 survBuf[]; };
#else
layout(binding=1) readonly buffer Surv { vec2 survBuf[]; };
#endif
layout(binding=2) buffer FftA { vec2 fftA[]; };
layout(binding=3) buffer FftB { vec2 fftB[]; };
layout(binding=4) buffer FftC { vec2 fftC[]; };
layout(binding=5) buffer Acc { vec4 acc[]; };
layout(binding=6) writeonly buffer Corr { vec2 corr[]; };
#ifdef EARLY_SELECT
layout(binding=7) buffer CorrWork { vec2 corrWork[]; };
#ifdef EARLY_VERIFY
layout(binding=8) buffer Witness { uint witness[]; };
#endif
#endif
layout(push_constant) uniform P {
  uint count;
  uint mode;
  uint samples;
  uint fftSize;
  uint hop;
  uint padLeft;
  uint firstBlock;
  uint blockCount;
  uint halfSpan;
  uint useFftGram;
  uint invFftBits;
  uint refOffset;
  uint dopplerIdx;
  uint row0;
  uint row1;
  uint aBase;
} p;
uint indexOf() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u; }
vec2 readRefF32(uint idx) {
  uvec4 b = refBuf[p.refOffset + idx];
  return vec2(f32_from_f64_bits(b.xy), f32_from_f64_bits(b.zw));
}
vec2 cmul(vec2 a, vec2 b) { return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
uint mulMod(uint a, uint si, uint N) {
  uint r = 0u;
  for (uint t = 0u; t < a; ++t) {
    uint rem = N - r;
    r = (si >= rem) ? (si - rem) : (r + si);
  }
  return r;
}
#ifdef EARLY_SELECT
vec2 packRowSample(uint row, uint si) {
  uint D = 2u * p.halfSpan + 1u;
  if (row < D) {
    int md = int(row) - int(p.halfSpan);
    vec2 sv = survBuf[si];
    if (md != 0) {
      uint kMod = mulMod(uint(abs(md)), si, p.samples);
      float ang = 6.28318530717958647692 * (float(kMod) / float(p.samples));
      float sAng = (md > 0) ? -ang : ang;
      sv = cmul(sv, vec2(cos(sAng), sin(sAng)));
    }
    return sv;
  } else {
#ifdef PACKED_REFERENCE
    vec2 rv = survBuf[p.samples + si];
#else
    vec2 rv = readRefF32(si);
#endif
    uint q = row - D;
    if (q != 0u) {
      uint kModR = mulMod(q, si, p.samples);
      float angR = 6.28318530717958647692 * (float(kModR) / float(p.samples));
      rv = cmul(rv, vec2(cos(angR), sin(angR)));
    }
    return rv;
  }
}
#endif
void main() {
  uint i = indexOf();
  if (i >= p.count) return;
  if (p.mode == 0u) {
    // Pack unmodulated reference rFull into fftA (once per chunk).
    uint b = i / p.fftSize;
    uint m = i - b * p.fftSize;
    if (b < p.blockCount) {
      uint outStart = (p.firstBlock + b) * p.hop;
      int ri = int(outStart) - int(p.padLeft) + int(m);
      vec2 v = (ri >= 0 && ri < int(p.samples)) ? readRefF32(uint(ri)) : vec2(0.0);
      fftA[i] = v;
#ifdef PACKED_REFERENCE
      // Only the center hop owns an output. Overlap halos must never race.
      if (m >= p.padLeft && m - p.padLeft < p.hop && uint(ri) < p.samples)
        survBuf[p.samples + uint(ri)] = v;
#endif
    } else {
      fftA[i] = vec2(0.0);
    }
    return;
  }
  if (p.mode == 1u) {
    // Pack exact per-sample Doppler-modulated sValid (fftB) and rValid (fftC) for dopplerIdx.
    uint b = i / p.fftSize;
    uint m = i - b * p.fftSize;
    if (b < p.blockCount) {
      uint outStart = (p.firstBlock + b) * p.hop;
      uint outEnd = min(outStart + p.hop, p.samples);
      uint outLen = outEnd - outStart;
      bool inValid = (m >= p.padLeft) && (m < p.padLeft + outLen);
      if (inValid) {
        uint si = outStart + (m - p.padLeft);
        int md = int(p.dopplerIdx) - int(p.halfSpan);
        vec2 sv = survBuf[si];
        vec2 phaseS=vec2(1.0,0.0);
        if (md != 0) {
          uint kMod = mulMod(uint(abs(md)), si, p.samples);
          float ang = 6.28318530717958647692 * (float(kMod) / float(p.samples));
          float sAng = (md > 0) ? -ang : ang;
          phaseS=vec2(cos(sAng), sin(sAng));
          sv = cmul(sv,phaseS);
        }
        fftB[i] = sv;
        if (p.useFftGram != 0u) {
#ifdef PACKED_REFERENCE
          vec2 rv = survBuf[p.samples + si];
#else
          vec2 rv = readRefF32(si);
#endif
          uint q = p.dopplerIdx;
          if (q != 0u) {
            uint kModR = mulMod(q, si, p.samples);
            float angR = 6.28318530717958647692 * (float(kModR) / float(p.samples));
            rv = cmul(rv, vec2(cos(angR), sin(angR)));
          }
#ifdef BATCH_BC
          fftB[p.count + i] = rv;
#else
          fftC[i] = rv;
#endif
        }
      } else {
        fftB[i] = vec2(0.0);
        if (p.useFftGram != 0u) {
#ifdef BATCH_BC
          fftB[p.count + i] = vec2(0.0);
#else
          fftC[i] = vec2(0.0);
#endif
        }
      }
    } else {
      fftB[i] = vec2(0.0);
      if (p.useFftGram != 0u) {
#ifdef BATCH_BC
        fftB[p.count + i] = vec2(0.0);
#else
        fftC[i] = vec2(0.0);
#endif
      }
    }
    return;
  }
  if (p.mode == 2u) {
    // Accumulate cross-spectrum for dopplerIdx in float-float precision.
    uint k = i;
    uint D = 2u * p.halfSpan + 1u;
    vec4 locS = acc[p.dopplerIdx * p.fftSize + k];
    if (p.useFftGram != 0u) {
      uint qr = p.dopplerIdx;
#ifdef BATCH_BC
      uint cOff = p.invFftBits;
#endif
      vec4 locR = acc[(D + qr) * p.fftSize + k];
      for (uint b = 0u; b < p.blockCount; ++b) {
        uint idx = b * p.fftSize + k;
        vec2 a = fftA[idx];
        locS = cff_madd_conj_f32_f32(locS, fftB[idx], a);
#ifdef BATCH_BC
        locR = cff_madd_conj_f32_f32(locR, fftB[cOff + idx], a);
#else
        locR = cff_madd_conj_f32_f32(locR, fftC[idx], a);
#endif
      }
      acc[p.dopplerIdx * p.fftSize + k] = locS;
      acc[(D + qr) * p.fftSize + k] = locR;
    } else {
      for (uint b = 0u; b < p.blockCount; ++b) {
        uint idx = b * p.fftSize + k;
        locS = cff_madd_conj_f32_f32(locS, fftB[idx], fftA[idx]);
      }
      acc[p.dopplerIdx * p.fftSize + k] = locS;
    }
    return;
  }
  if (p.mode == 3u) {
    vec4 a = acc[i];
    float invFft = uintBitsToFloat(p.invFftBits);
    corr[i] = vec2(a.x * invFft, a.z * invFft);
    return;
  }
#ifdef EARLY_SELECT
  if (p.mode == 6u) {
    // Pack an arbitrary pair of correlation rows (p.row0, p.row1) into fftB (+ fftB[count+i] or fftC).
#ifdef EARLY_VERIFY
    if (p.aBase != 0u && i == 0u) {
      atomicAdd(witness[0], 1u);
    }
#endif
    uint b = i / p.fftSize;
    uint m = i - b * p.fftSize;
    vec2 v0 = vec2(0.0);
    vec2 v1 = vec2(0.0);
    if (b < p.blockCount) {
      uint outStart = (p.firstBlock + b) * p.hop;
      uint outEnd = min(outStart + p.hop, p.samples);
      uint outLen = outEnd - outStart;
      if (m >= p.padLeft && m < p.padLeft + outLen) {
        uint si = outStart + (m - p.padLeft);
        v0 = packRowSample(p.row0, si);
        v1 = packRowSample(p.row1, si);
      }
    }
    fftB[i] = v0;
#ifdef BATCH_BC
    fftB[p.count + i] = v1;
#else
    fftC[i] = v1;
#endif
    return;
  }
  if (p.mode == 7u) {
    // Accumulate cross-spectrum for row pair (p.row0, p.row1) in exact block order.
    uint k = i;
    vec4 loc0 = acc[p.row0 * p.fftSize + k];
    vec4 loc1 = acc[p.row1 * p.fftSize + k];
#ifdef BATCH_BC
    uint cOff = p.invFftBits;
#endif
    for (uint b = 0u; b < p.blockCount; ++b) {
      uint idx = b * p.fftSize + k;
      vec2 a = fftA[p.aBase + idx];
      loc0 = cff_madd_conj_f32_f32(loc0, fftB[idx], a);
#ifdef BATCH_BC
      loc1 = cff_madd_conj_f32_f32(loc1, fftB[cOff + idx], a);
#else
      loc1 = cff_madd_conj_f32_f32(loc1, fftC[idx], a);
#endif
    }
    acc[p.row0 * p.fftSize + k] = loc0;
    acc[p.row1 * p.fftSize + k] = loc1;
    return;
  }
  if (p.mode == 8u) {
    // Stage 1: gather & scale 2*halfSpan non-static S planes from acc -> contiguous corrWork.
    uint plane = i / p.fftSize;
    uint k = i - plane * p.fftSize;
    uint srcRow = (plane < p.halfSpan) ? plane : (plane + 1u);
    vec4 a = acc[srcRow * p.fftSize + k];
    float invFft = uintBitsToFloat(p.invFftBits);
    corrWork[i] = vec2(a.x * invFft, a.z * invFft);
    return;
  }
  if (p.mode == 9u) {
    // Stage 1: scatter 2*halfSpan IFFT'd non-static S planes from corrWork -> corr.
    uint plane = i / p.fftSize;
    uint k = i - plane * p.fftSize;
    uint dstRow = (plane < p.halfSpan) ? plane : (plane + 1u);
    corr[dstRow * p.fftSize + k] = corrWork[i];
    return;
  }
  if (p.mode == 10u) {
    // Stage 2 (conditional): gather & scale static S[H] and all R[0..2H] planes -> corrWork.
    uint D = 2u * p.halfSpan + 1u;
    uint plane = i / p.fftSize;
    uint k = i - plane * p.fftSize;
    uint srcRow = (plane == 0u) ? p.halfSpan : (D + plane - 1u);
    vec4 a = acc[srcRow * p.fftSize + k];
    float invFft = uintBitsToFloat(p.invFftBits);
    corrWork[i] = vec2(a.x * invFft, a.z * invFft);
    return;
  }
  if (p.mode == 11u) {
    // Stage 2 (conditional): scatter IFFT'd static S[H] and R[0..2H] planes -> corr.
#ifdef EARLY_VERIFY
    if (i == 0u) {
      atomicAdd(witness[1], 1u);
    }
#endif
    uint D = 2u * p.halfSpan + 1u;
    uint plane = i / p.fftSize;
    uint k = i - plane * p.fftSize;
    uint dstRow = (plane == 0u) ? p.halfSpan : (D + plane - 1u);
    corr[dstRow * p.fftSize + k] = corrWork[i];
    return;
  }
#endif
}
)glsl";
  }

  static std::string selectAndAssembleShaderSource(bool diagEnabled = false) {
    return std::string("#version 450\n") +
      (diagEnabled ? "#define VW_SPARSE_DIAG 1\n" : "") + float_float::glsl + R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Ref { uvec4 refBuf[]; };
layout(binding=1) readonly buffer Surv { vec2 survBuf[]; };
layout(binding=2) readonly buffer Corr { vec2 corr[]; };
layout(binding=3) buffer LagEnergy { float lagEnergy[]; };
layout(binding=4) buffer State { uint st[]; };
layout(binding=5) writeonly buffer Normal { vec4 normal[]; };
layout(binding=6) writeonly buffer Rhs { vec4 rhs[]; };
layout(push_constant) uniform P {
  uint count;
  uint mode;
  uint samples;
  uint fftSize;
  uint halfSpan;
  uint maxLags;
  uint spanCount;
  uint minRatioBits;
  int effMinLag;
  uint maxTriSize;
  uint refOffset;
  uint unused1;
} p;
shared uint shCount[128];
shared float shBestE[128];
shared uint shBestIdx[128];
shared int shPicked[32];
uint indexOf() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u; }
uint posFloatOrderBits(float v) {
  if (isnan(v) || v <= 0.0) return 0u;
  if (isinf(v)) return 0x7f7fffffu;
  return floatBitsToUint(v);
}
vec2 readRefF32(uint idx) {
  uvec4 b = refBuf[p.refOffset + idx];
  return vec2(f32_from_f64_bits(b.xy), f32_from_f64_bits(b.zw));
}
vec2 cmul(vec2 a, vec2 b) { return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
uint mulMod(uint a, uint si, uint N) {
  uint r = 0u;
  for (uint t = 0u; t < a; ++t) {
    uint rem = N - r;
    r = (si >= rem) ? (si - rem) : (r + si);
  }
  return r;
}
bool betterCand(float ea, uint ia, float eb, uint ib, int minLag) {
  if (ia == 0xffffffffu) return false;
  if (ib == 0xffffffffu) return true;
  if (ea != eb) return ea > eb;
  int la = minLag + int(ia);
  int lb = minLag + int(ib);
  int aa = abs(la), ab = abs(lb);
  if (aa != ab) return aa < ab;
  return la < lb;
}
void triUnpack(uint M, uint idx, out uint row, out uint col) {
  uint lo = 0u, hi = M - 1u;
  while (lo < hi) {
    uint mid = (lo + hi + 1u) >> 1u;
    uint start = mid * M - ((mid * (mid - 1u)) >> 1u);
    if (start <= idx) lo = mid;
    else hi = mid - 1u;
  }
  row = lo;
  col = row + (idx - (row * M - ((row * (row - 1u)) >> 1u)));
}
uint triIndex(uint n, uint r, uint c) {
  return r * n - ((r * (r - 1u)) >> 1u) + (c - r);
}
void unpackUniqueGram(uint idx, uint K, uint D, out uint k1, out uint k2, out int dm) {
  uint M = K * D;
  if (idx < M) {
    k1 = idx / D;
    k2 = k1;
    dm = int(idx - k1 * D);
  } else {
    uint W = 2u * D - 1u;
    uint off = idx - M;
    uint pairIdx = off / W;
    uint dmOff = off - pairIdx * W;
    uint rPair, cPair;
    triUnpack(K - 1u, pairIdx, rPair, cPair);
    k1 = rPair;
    k2 = cPair + 1u;
    dm = int(dmOff) - int(D - 1u);
  }
}
void scatterGramEntry(uint M, uint D, uint k1, uint k2, int dm, vec4 val) {
  uint d1Start = (dm < 0) ? uint(-dm) : 0u;
  uint d1End = (dm > 0) ? (D - uint(dm)) : D;
  for (uint d1 = d1Start; d1 < d1End; ++d1) {
    uint d2 = uint(int(d1) + dm);
    uint row = k1 * D + d1;
    uint col = k2 * D + d2;
    normal[triIndex(M, row, col)] = val;
  }
}
void main() {
  uint i = indexOf();
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint D = 2u * p.halfSpan + 1u;
  if (p.mode == 0u) {
    if (i >= p.spanCount) return;
    int lag = p.effMinLag + int(i);
    uint u = (lag >= 0) ? uint(lag) : (p.fftSize - uint(-lag));
    vec2 eAcc = vec2(0.0);
    for (uint d = 0u; d < D; ++d) {
      if (d == p.halfSpan) continue;
      vec2 c = corr[d * p.fftSize + u];
      eAcc = ff_add(eAcc, ff_norm2_f32(c));
    }
    float e = eAcc.x;
    lagEnergy[i] = (ff_finite(eAcc) && e > 0.0) ? e : 0.0;
    return;
  }
  if (p.mode == 1u) {
    if (wg != 0u) return;
    if (p.spanCount == 0u || p.maxLags == 0u) {
      if (lid == 0u) {
        st[0] = 0u; st[1] = 0u;
#ifdef VW_SPARSE_DIAG
        st[36] = 0u; st[37] = 0u; st[38] = 0u; st[39] = 0u;
#endif
      }
      return;
    }
    uint target = p.spanCount >> 1u;
    uint lo = 0u, hi = 0x7f7fffffu;
    for (uint iter = 0u; iter < 31u; ++iter) {
      uint mid = lo + ((hi - lo) >> 1u);
      uint localLe = 0u;
      for (uint idx = lid; idx < p.spanCount; idx += 128u) {
        if (posFloatOrderBits(lagEnergy[idx]) <= mid) ++localLe;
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
    float medianE = uintBitsToFloat(lo);
    float ratio = uintBitsToFloat(p.minRatioBits);
    float threshold = (ratio > 0.0) ? (ratio * medianE) : 0.0;
#ifdef VW_SPARSE_DIAG
    float localMaxE = 0.0;
    for (uint idx = lid; idx < p.spanCount; idx += 128u) {
      float e = lagEnergy[idx];
      if (e > localMaxE) localMaxE = e;
    }
    shBestE[lid] = localMaxE;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s && shBestE[lid + s] > shBestE[lid]) shBestE[lid] = shBestE[lid + s];
      memoryBarrierShared(); barrier();
    }
    float maxLagE = shBestE[0];
    barrier();
    float minPickedE = 0.0;
#endif
    uint pickedCount = 0u;
    for (uint pick = 0u; pick < p.maxLags; ++pick) {
      float bestE = -1.0;
      uint bestIdx = 0xffffffffu;
      for (uint idx = lid; idx < p.spanCount; idx += 128u) {
        float e = lagEnergy[idx];
        if (e > 0.0 && e >= threshold) {
          if (betterCand(e, idx, bestE, bestIdx, p.effMinLag)) {
            bestE = e;
            bestIdx = idx;
          }
        }
      }
      shBestE[lid] = bestE;
      shBestIdx[lid] = bestIdx;
      memoryBarrierShared(); barrier();
      for (uint s = 64u; s > 0u; s >>= 1u) {
        if (lid < s) {
          if (betterCand(shBestE[lid + s], shBestIdx[lid + s], shBestE[lid], shBestIdx[lid], p.effMinLag)) {
            shBestE[lid] = shBestE[lid + s];
            shBestIdx[lid] = shBestIdx[lid + s];
          }
        }
        memoryBarrierShared(); barrier();
      }
      uint winIdx = shBestIdx[0];
      if (winIdx == 0xffffffffu) break;
      if (lid == 0u) {
        shPicked[pickedCount] = p.effMinLag + int(winIdx);
#ifdef VW_SPARSE_DIAG
        minPickedE = shBestE[0];
#endif
        lagEnergy[winIdx] = -1.0;
      }
      ++pickedCount;
      memoryBarrierBuffer(); memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      // Insertion sort picked lags ascending (matches CPU std::sort).
      for (uint a = 1u; a < pickedCount; ++a) {
        int key = shPicked[a];
        int b = int(a) - 1;
        while (b >= 0 && shPicked[b] > key) {
          shPicked[b + 1] = shPicked[b];
          --b;
        }
        shPicked[b + 1] = key;
      }
      st[0] = pickedCount;
      st[1] = pickedCount * D;
      for (uint k = 0u; k < pickedCount; ++k) {
        st[4u + k] = uint(shPicked[k]);
      }
#ifdef VW_SPARSE_DIAG
      st[36] = floatBitsToUint(medianE);
      st[37] = floatBitsToUint(maxLagE);
      st[38] = floatBitsToUint(minPickedE);
      st[39] = floatBitsToUint(threshold);
#endif
    }
    return;
  }
  if (p.mode == 2u) {
    uint K = st[0];
    uint M = st[1];
    if (K == 0u || M == 0u) return;
    if (i < M) {
      uint k1 = i / D, d1 = i - k1 * D;
      int l1 = int(st[4u + k1]);
      uint u1 = (l1 >= 0) ? uint(l1) : (p.fftSize - uint(-l1));
      rhs[i] = cff_from_vec2(corr[d1 * p.fftSize + u1]);
    }
    uint W = 2u * D - 1u;
    uint uniqueCount = M + ((K * (K - 1u)) >> 1u) * W;
    if (i >= uniqueCount) return;
    uint k1, k2;
    int dm;
    unpackUniqueGram(i, K, D, k1, k2, dm);
    int l1 = int(st[4u + k1]);
    int l2 = int(st[4u + k2]);
    uint v = uint(l2 - l1);
    vec4 gVal;
    if (dm <= 0) {
      uint q = uint(-dm);
      vec2 cr = corr[(D + q) * p.fftSize + v];
      vec2 ph = vec2(1.0, 0.0);
      if (q != 0u) {
        int l1Mod = l1 % int(p.samples);
        if (l1Mod < 0) l1Mod += int(p.samples);
        uint kMod = mulMod(q, uint(l1Mod), p.samples);
        float ang = -6.28318530717958647692 * (float(kMod) / float(p.samples));
        ph = vec2(cos(ang), sin(ang));
      }
      gVal = cff_madd_f32_f32(cff_zero(), ph, vec2(cr.x, -cr.y));
    } else {
      uint q = uint(dm);
      uint negV = (v == 0u) ? 0u : (p.fftSize - v);
      vec2 cr = corr[(D + q) * p.fftSize + negV];
      int l2Mod = l2 % int(p.samples);
      if (l2Mod < 0) l2Mod += int(p.samples);
      uint kMod = mulMod(q, uint(l2Mod), p.samples);
      float ang = 6.28318530717958647692 * (float(kMod) / float(p.samples));
      vec2 ph = vec2(cos(ang), sin(ang));
      gVal = cff_madd_f32_f32(cff_zero(), ph, cr);
    }
    // Subtract exact finite-support excess edge samples:
    // Full FFT sum covers u in [v, N-1]; true support is u in [max(v, -l1), min(N-1, N-1-l1)].
    uint uStart = 0u, uEnd = 0u;
    if (l1 > 0) {
      uint rEdge = (uint(l1) >= p.samples) ? 0u : (p.samples - uint(l1));
      uStart = max(v, rEdge);
      uEnd = p.samples;
    } else if (l1 < 0 && l2 < 0) {
      uStart = v;
      uEnd = min(p.samples, uint(-l1));
    }
    if (uStart < uEnd) {
      vec4 edgeAcc = cff_zero();
      uint absDm = uint(abs(dm));
      for (uint u = uStart; u < uEnd; ++u) {
        vec2 r1 = readRefF32(u);
        vec2 r2 = readRefF32(u - v);
        if (dm == 0) {
          edgeAcc = cff_madd_conj_f32_f32(edgeAcc, r2, r1);
        } else {
          vec2 prod = vec2(r1.x * r2.x + r1.y * r2.y, r1.x * r2.y - r1.y * r2.x);
          int nWrap = (int(u) + l1) % int(p.samples);
          if (nWrap < 0) nWrap += int(p.samples);
          uint kMod = mulMod(absDm, uint(nWrap), p.samples);
          float ang = 6.28318530717958647692 * (float(kMod) / float(p.samples));
          if (dm < 0) ang = -ang;
          vec2 ph = vec2(cos(ang), sin(ang));
          edgeAcc = cff_madd_f32_f32(edgeAcc, prod, ph);
        }
      }
      gVal = cff_sub(gVal, edgeAcc);
    }
    if (k1 == k2 && dm == 0) gVal.zw = vec2(0.0);
    scatterGramEntry(M, D, k1, k2, dm, gVal);
    return;
  }
  if (p.mode == 3u) {
    // Exact direct normal equations for small CPIs (N <= 65536 or large maxShift),
    // deduplicated by unique (k1, k2, dm) inner products.
    uint K = st[0];
    uint M = st[1];
    if (K == 0u || M == 0u) return;
    float invN = 1.0 / float(p.samples);
    if (i < M) {
      uint k1 = i / D, d1 = i - k1 * D;
      int l1 = int(st[4u + k1]);
      int m1 = int(d1) - int(p.halfSpan);
      uint absM1 = uint(abs(m1));
      vec4 accRhs = cff_zero();
      for (uint n = 0u; n < p.samples; ++n) {
        int idx1 = int(n) - l1;
        if (idx1 >= 0 && idx1 < int(p.samples)) {
          vec2 rv = readRefF32(uint(idx1));
          vec2 ph = vec2(1.0, 0.0);
          if (m1 != 0) {
            uint kMod = mulMod(absM1, n, p.samples);
            float ang = 6.28318530717958647692 * float(kMod) * invN;
            if (m1 > 0) ang = -ang;
            ph = vec2(cos(ang), sin(ang));
          }
          vec2 phic = cmul(vec2(rv.x, -rv.y), ph);
          accRhs = cff_madd_f32_f32(accRhs, phic, survBuf[n]);
        }
      }
      rhs[i] = accRhs;
    }
    uint W = 2u * D - 1u;
    uint uniqueCount = M + ((K * (K - 1u)) >> 1u) * W;
    if (i >= uniqueCount) return;
    uint k1, k2;
    int dm;
    unpackUniqueGram(i, K, D, k1, k2, dm);
    int l1 = int(st[4u + k1]);
    int l2 = int(st[4u + k2]);
    uint absDm = uint(abs(dm));
    vec4 accG = cff_zero();
    for (uint n = 0u; n < p.samples; ++n) {
      int idx1 = int(n) - l1;
      int idx2 = int(n) - l2;
      if (idx1 >= 0 && idx1 < int(p.samples) && idx2 >= 0 && idx2 < int(p.samples)) {
        vec2 r1 = readRefF32(uint(idx1));
        vec2 r2 = readRefF32(uint(idx2));
        if (dm == 0) {
          accG = cff_madd_conj_f32_f32(accG, r2, r1);
        } else {
          uint kMod = mulMod(absDm, n, p.samples);
          float ang = 6.28318530717958647692 * float(kMod) * invN;
          if (dm < 0) ang = -ang;
          vec2 ph = vec2(cos(ang), sin(ang));
          vec2 p1 = vec2(r1.x * r2.x + r1.y * r2.y, r1.x * r2.y - r1.y * r2.x);
          accG = cff_madd_f32_f32(accG, p1, ph);
        }
      }
    }
    if (k1 == k2 && dm == 0) accG.zw = vec2(0.0);
    scatterGramEntry(M, D, k1, k2, dm, accG);
  }
}
)glsl";
  }

  static std::string choleskyShaderSource() {
    return std::string("#version 450\n") + float_float::glsl + R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Normal { vec4 normal[]; };
layout(binding=1) readonly buffer Rhs { vec4 rhs[]; };
layout(binding=2) buffer CholWork { vec4 cholL[]; };
layout(binding=3) writeonly buffer Weights { vec2 weights[]; };
layout(binding=4) buffer State { uint st[]; };
layout(push_constant) uniform P {
  uint count;
  uint maxBasis;
  uint diagLoadBits;
  uint unused0;
  uint unused1;
  uint unused2;
  uint unused3;
  uint unused4;
} p;
shared vec2 shF[128];
shared vec4 shC[128];
shared vec2 shLoading;
shared vec2 shInvDiag;
shared uint shFailed;
uint triIndex(uint n, uint r, uint c) {
  return r * n - ((r * (r - 1u)) >> 1u) + (c - r);
}
void main() {
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  if (wg != 0u) return;
  uint lid = gl_LocalInvocationID.x;
  uint K = st[0];
  uint M = st[1];
  if (K == 0u || M == 0u || M > p.maxBasis) {
    if (lid == 0u) { st[2] = 0u; st[3] = 0u; }
    return;
  }
  if (lid == 0u) shFailed = 0u;
  memoryBarrierShared(); barrier();

  // Compute trace = sum_i A[i,i].real.
  vec2 trPart = vec2(0.0);
  for (uint i = lid; i < M; i += 128u) {
    trPart = ff_add(trPart, normal[triIndex(M, i, i)].xy);
  }
  shF[lid] = trPart;
  memoryBarrierShared(); barrier();
  for (uint s = 64u; s > 0u; s >>= 1u) {
    if (lid < s) shF[lid] = ff_add(shF[lid], shF[lid + s]);
    memoryBarrierShared(); barrier();
  }
  if (lid == 0u) {
    vec2 tr = shF[0];
    float diagLoad = uintBitsToFloat(p.diagLoadBits);
    vec2 loading = ff_mul(ff_from_f32(diagLoad), ff_div(tr, ff_from_u32(M)));
    if (!ff_finite(tr) || !(tr.x > 0.0) || !ff_finite(loading) || loading.x < 0.0) {
      shFailed = 1u;
    } else {
      shLoading = loading;
    }
  }
  memoryBarrierShared(); barrier();
  if (shFailed != 0u) {
    if (lid == 0u) { st[2] = 0u; st[3] = 0u; }
    return;
  }

  uint invDiagOff = M * M;
  uint yOff = invDiagOff + M;
  uint wOff = yOff + M;

  // Column-by-column parallel Hermitian Cholesky: A + loading * I = L * L^H.
  for (uint j = 0u; j < M; ++j) {
    vec2 normPart = vec2(0.0);
    for (uint m = lid; m < j; m += 128u) {
      normPart = ff_add(normPart, cff_norm2(cholL[j * M + m]));
    }
    shF[lid] = normPart;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shF[lid] = ff_add(shF[lid], shF[lid + s]);
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      vec2 d = ff_sub(ff_add(normal[triIndex(M, j, j)].xy, shLoading), shF[0]);
      if (!ff_finite(d) || !ff_gt(d, vec2(1e-30, 0.0))) {
        shFailed = 1u;
      } else {
        vec2 diagJ = ff_sqrt(d);
        vec2 invD = ff_rcp(diagJ);
        shInvDiag = invD;
        cholL[j * M + j] = vec4(diagJ, 0.0, 0.0);
        cholL[invDiagOff + j] = vec4(invD, 0.0, 0.0);
      }
    }
    memoryBarrierBuffer(); memoryBarrierShared(); barrier();
    if (shFailed != 0u) {
      if (lid == 0u) { st[2] = 0u; st[3] = 0u; }
      return;
    }
    vec2 invD = shInvDiag;
    for (uint row = j + 1u + lid; row < M; row += 128u) {
      vec4 sum = cff_conj(normal[triIndex(M, j, row)]);
      for (uint m = 0u; m < j; ++m) {
        sum = cff_sub(sum, cff_mul(cholL[row * M + m], cff_conj(cholL[j * M + m])));
      }
      cholL[row * M + j] = cff_mul_real(sum, invD);
    }
    memoryBarrierBuffer(); barrier();
  }

  // Forward substitution: L * y = rhs.
  for (uint i = 0u; i < M; ++i) {
    vec4 part = cff_zero();
    for (uint m = lid; m < i; m += 128u) {
      part = cff_add(part, cff_mul(cholL[i * M + m], cholL[yOff + m]));
    }
    shC[lid] = part;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shC[lid] = cff_add(shC[lid], shC[lid + s]);
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      vec4 yi = cff_mul_real(cff_sub(rhs[i], shC[0]), cholL[invDiagOff + i].xy);
      cholL[yOff + i] = yi;
    }
    memoryBarrierBuffer(); barrier();
  }

  // Backward substitution: L^H * w = y.
  for (int iSigned = int(M) - 1; iSigned >= 0; --iSigned) {
    uint i = uint(iSigned);
    vec4 part = cff_zero();
    for (uint m = i + 1u + lid; m < M; m += 128u) {
      part = cff_add(part, cff_mul(cff_conj(cholL[m * M + i]), cholL[wOff + m]));
    }
    shC[lid] = part;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shC[lid] = cff_add(shC[lid], shC[lid + s]);
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      vec4 wi = cff_mul_real(cff_sub(cholL[yOff + i], shC[0]), cholL[invDiagOff + i].xy);
      if (!cff_finite(wi)) shFailed = 1u;
      cholL[wOff + i] = wi;
    }
    memoryBarrierBuffer(); memoryBarrierShared(); barrier();
    if (shFailed != 0u) {
      if (lid == 0u) { st[2] = 0u; st[3] = 0u; }
      return;
    }
  }

  for (uint i = lid; i < M; i += 128u) {
    vec4 wi = cholL[wOff + i];
    weights[i] = vec2(wi.x, wi.z);
  }
  if (lid == 0u) {
    st[2] = 1u;
    st[3] = 0u;
  }
}
)glsl";
  }

  static std::string applyGuardShaderSource(bool packedReference = false) {
    return std::string("#version 450\n") +
      (packedReference ? "#define PACKED_REFERENCE 1\n" : "") + float_float::glsl + R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Ref { uvec4 refBuf[]; };
layout(binding=1) buffer Surv { vec2 survBuf[]; };
layout(binding=2) readonly buffer Weights { vec2 weights[]; };
layout(binding=3) buffer State { uint st[]; };
layout(binding=4) buffer EnergyPartials { vec4 ePartials[]; };
layout(binding=5) buffer Scratch { vec2 scratchBuf[]; };
layout(push_constant) uniform P {
  uint count;
  uint mode;
  uint samples;
  uint halfSpan;
  uint groups;
  uint refOffset;
  uint unused1;
  uint unused2;
} p;
shared int shLags[32];
shared vec2 shW[288];
shared vec2 shPre[128];
shared vec2 shPost[128];
shared uint shBad;
uint indexOf() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u; }
vec2 readRefF32(uint idx) {
  uvec4 b = refBuf[p.refOffset + idx];
  return vec2(f32_from_f64_bits(b.xy), f32_from_f64_bits(b.zw));
}
vec2 cmul(vec2 a, vec2 b) { return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
vec2 computePred(uint n, uint activeK, uint D) {
  float ang = 6.28318530717958647692 * (float(n) / float(p.samples));
  vec2 zPos = vec2(cos(ang), sin(ang));
  vec2 zNeg = vec2(zPos.x, -zPos.y);
  vec2 ph[9];
  ph[p.halfSpan] = vec2(1.0, 0.0);
  for (uint step = 1u; step <= p.halfSpan; ++step) {
    ph[p.halfSpan + step] = cmul(ph[p.halfSpan + step - 1u], zPos);
    ph[p.halfSpan - step] = cmul(ph[p.halfSpan - step + 1u], zNeg);
  }
  vec2 pred = vec2(0.0);
  for (uint k = 0u; k < activeK; ++k) {
    int idx = int(n) - shLags[k];
    if (idx >= 0 && idx < int(p.samples)) {
      vec2 wk = vec2(0.0);
      uint base = k * D;
      for (uint d = 0u; d < D; ++d) {
        wk += cmul(shW[base + d], ph[d]);
      }
#ifdef PACKED_REFERENCE
      pred += cmul(survBuf[p.samples + uint(idx)], wk);
#else
      pred += cmul(readRefF32(uint(idx)), wk);
#endif
    }
  }
  return pred;
}
void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint D = 2u * p.halfSpan + 1u;
  if (p.mode == 0u) {
    if (wg >= p.groups) return;
    uint activeK = st[0];
    uint M = st[1];
    if (st[2] == 0u || activeK == 0u || M == 0u) return;
    if (lid < activeK) shLags[lid] = int(st[4u + lid]);
    for (uint idx = lid; idx < M; idx += 128u) shW[idx] = weights[idx];
    if (lid == 0u) shBad = 0u;
    memoryBarrierShared(); barrier();

    uint stride = p.groups * 128u;
    vec2 preAcc = vec2(0.0), postAcc = vec2(0.0);
    uint localBad = 0u;
    for (uint n = wg * 128u + lid; n < p.samples; n += stride) {
      vec2 s = survBuf[n];
      vec2 pred = computePred(n, activeK, D);
      if (any(isnan(s)) || any(isinf(s)) || any(isnan(pred)) || any(isinf(pred))) {
        localBad = 1u;
      } else {
        vec2 clean = s - pred;
        if (any(isnan(clean)) || any(isinf(clean))) {
          localBad = 1u;
        } else {
          // Write residual into scratchBuf (never mutate survBuf before guard passes).
          scratchBuf[n] = clean;
          preAcc = ff_add_sloppy(preAcc, ff_norm2_f32(s));
          postAcc = ff_add_sloppy(postAcc, ff_norm2_f32(clean));
        }
      }
    }
    shPre[lid] = preAcc;
    shPost[lid] = postAcc;
    if (localBad != 0u) atomicOr(shBad, 1u);
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shPre[lid] = ff_add_sloppy(shPre[lid], shPre[lid + s]);
        shPost[lid] = ff_add_sloppy(shPost[lid], shPost[lid + s]);
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      ePartials[2u * wg] = vec4(shPre[0].x, shPre[0].y, shPost[0].x, shPost[0].y);
      ePartials[2u * wg + 1u] = vec4(uintBitsToFloat(shBad), 0.0, 0.0, 0.0);
    }
    return;
  }
  if (p.mode == 1u) {
    if (wg != 0u) return;
    if (st[2] == 0u || st[0] == 0u) {
      if (lid == 0u) st[3] = 0u;
      return;
    }
    if (lid == 0u) shBad = 0u;
    memoryBarrierShared(); barrier();
    vec2 preAcc = vec2(0.0), postAcc = vec2(0.0);
    uint localBad = 0u;
    for (uint g = lid; g < p.groups; g += 128u) {
      vec4 ep = ePartials[2u * g];
      preAcc = ff_add(preAcc, ep.xy);
      postAcc = ff_add(postAcc, ep.zw);
      if (floatBitsToUint(ePartials[2u * g + 1u].x) != 0u) localBad = 1u;
    }
    shPre[lid] = preAcc;
    shPost[lid] = postAcc;
    if (localBad != 0u) atomicOr(shBad, 1u);
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shPre[lid] = ff_add(shPre[lid], shPre[lid + s]);
        shPost[lid] = ff_add(shPost[lid], shPost[lid + s]);
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      vec2 preTot = shPre[0], postTot = shPost[0];
      bool fail = (shBad != 0u) || !ff_finite(preTot) || !ff_finite(postTot) || ff_gt(postTot, preTot);
      st[3] = fail ? 1u : 0u;
    }
    return;
  }
  if (p.mode == 2u) {
    // Reversible atomic commit: copy scratchBuf -> survBuf ONLY when solve succeeded
    // and finite/energy guard passed (st[3] == 0). On rejection, survBuf is untouched
    // and therefore 100% bitwise preserved.
    if (st[3] != 0u || st[2] == 0u || st[0] == 0u) return;
    uint n = indexOf();
    if (n >= p.samples) return;
    survBuf[n] = scratchBuf[n];
  }
}
)glsl";
  }

  static std::vector<std::pair<std::string, std::string>> shaderSources() {
    return {
      {"sparse_eca_cd_fft", fftPackAccumShaderSource()},
      {"sparse_eca_cd_assemble", selectAndAssembleShaderSource()},
      {"sparse_eca_cd_cholesky", choleskyShaderSource()},
      {"sparse_eca_cd_apply", applyGuardShaderSource()},
    };
  }

  Stage(Context& context, const Config& cfg, uint32_t samples, Buffer& refF64, Buffer& survF32, uint32_t refOffset = 0u,
        bool ownsSurveillanceTail = false, bool forceFallbackBatchBc = false, bool forceFallbackTail = false,
        bool forceFallbackEarlySelect = false, FaultInjection faultInject = {})
      : context_(context), config_(cfg), samples_(samples), refOffset_(refOffset) {
    config_.validate();
    if (!samples || uint64_t(refOffset_) + uint64_t(samples) > refF64.bytes / 16ull || survF32.bytes < uint64_t(samples) * 8ull ||
        &refF64.context != &context || &survF32.context != &context)
      throw std::invalid_argument("GPU Sparse ECA-CD buffer geometry invalid");

    auto envEnabled = [](const char* key) {
      const char* v = std::getenv(key);
      return v && v[0] == '1' && v[1] == '\0';
    };
    auto envZero = [](const char* key) {
      const char* v = std::getenv(key);
      return v && v[0] == '0' && v[1] == '\0';
    };
    statsEnabled_ = ::blah2::vw_trace::enabled() || envEnabled("VW_OPT_SPARSE_STATS");
    earlyVerify_ = envEnabled("VW_OPT_SPARSE_EARLY_VERIFY");
    const bool batchBcRequested = envEnabled("VW_OPT_SPARSE_BATCH_BC");
    const bool tailRequested = envEnabled("VW_OPT_SPARSE_TAIL");
    const bool earlySelectRequested = envEnabled("VW_OPT_SPARSE_EARLY_SELECT");
    const bool retainADisabled = envZero("VW_OPT_SPARSE_EARLY_RETAIN_A");

    halfSpan_ = config_.dopplerHalfSpanBins;
    numDoppler_ = 2u * halfSpan_ + 1u;
    autoSelect_ = config_.explicitLags.empty();
    energyGroups_ = std::max<uint32_t>(1u, std::min<uint32_t>(256u, (samples + 127u) / 128u));

    const auto local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    stateBuf_ = std::make_unique<Buffer>(context, 64ull * 4ull, local);

    int32_t searchMinLag = autoSelect_ ? config_.minLag : config_.explicitLags.front();
    int32_t searchMaxLag = autoSelect_ ? config_.maxLag : config_.explicitLags.back();
    const int32_t maxReach = int32_t(std::min<uint64_t>(uint64_t(samples) - 1ull, uint64_t(INT32_MAX)));
    effMinLag_ = std::max(searchMinLag, -maxReach);
    effMaxLag_ = std::min(searchMaxLag, maxReach);
    if (effMinLag_ > effMaxLag_) {
      noop_ = true;
      residualOutPtr_ = &survF32;
      gpu_reference::CommandOwner init(context);
      init.allocate();
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      check(vkBeginCommandBuffer(init.command, &bi), "Sparse ECA-CD noop init");
      vkCmdFillBuffer(init.command, stateBuf_->handle, 0, stateBuf_->bytes, 0);
      barrier(init.command);
      check(vkEndCommandBuffer(init.command), "Sparse ECA-CD noop init");
      gpu_reference::submitAndWait(context, init.command, "Sparse ECA-CD noop init");
      return;
    }

    spanCount_ = uint32_t(int64_t(effMaxLag_) - int64_t(effMinLag_) + 1);
    maxLagsCap_ = autoSelect_ ? std::min<uint32_t>(config_.maxLags, spanCount_)
                              : uint32_t(config_.explicitLags.size());
    maxBasis_ = maxLagsCap_ * numDoppler_;
    maxTriSize_ = (maxBasis_ * (maxBasis_ + 1u)) / 2u;
    maxUniqueGram_ = maxBasis_ + ((maxLagsCap_ * (maxLagsCap_ - 1u)) / 2u) * (2u * numDoppler_ - 1u);

    const int64_t lagSpan = std::max<int64_t>(0, int64_t(effMaxLag_) - int64_t(effMinLag_));
    padLeft_ = uint32_t(std::max<int64_t>({int64_t(0), int64_t(effMaxLag_), lagSpan}));
    const int64_t basePadRight = std::max<int64_t>(int64_t(0), -int64_t(effMinLag_));
    const int64_t gramPadRight = std::max<int64_t>(basePadRight, lagSpan);
    const int64_t gramMaxShift = int64_t(padLeft_) + gramPadRight;

    useFftGram_ = (samples > 65536u) && (gramMaxShift * 4 < int64_t(samples));
    needFftPass_ = autoSelect_ || useFftGram_;
    // Only a transient buffer whose owner explicitly lends its tail can
    // hold packed reference samples. No new allocations, bindings or waits.
    // Pack mode 0 writes one copy per hop. Its existing compute barrier
    // covers mode 1. All hops finish before the guarded residual pass.
    const bool packedReference = ownsSurveillanceTail && useFftGram_ &&
      survF32.bytes >= uint64_t(samples) * 16ull && refF64.handle != survF32.handle;
    const int64_t maxShift = useFftGram_ ? gramMaxShift : (int64_t(padLeft_) + basePadRight);

    if (needFftPass_) {
      uint64_t fn = 256u;
      const uint64_t minFftForOverlap = uint64_t(std::max<int64_t>(1, maxShift * 8));
      while (fn < minFftForOverlap && fn < 65536u) fn <<= 1u;
      while (fn < uint64_t(maxShift * 2 + 64)) fn <<= 1u;
      if (samples >= 65536u && fn < 4096u) fn = 4096u;
      fftSize_ = uint32_t(fn);

      hop_ = std::max<uint32_t>(1u, fftSize_ - uint32_t(maxShift));
      numBlocks_ = (samples + hop_ - 1u) / hop_;
      chunkBlocks_ = std::max<uint32_t>(1u, std::min<uint32_t>(
          numBlocks_, std::min<uint32_t>(32u, std::max<uint32_t>(1u, 262144u / fftSize_))));
      // corrS uses numDoppler_ batches; corrR uses numDoppler_ symmetry-reduced batches (q in [0..2*halfSpan]).
      corrBatches_ = useFftGram_ ? (2u * numDoppler_) : numDoppler_;

      const uint64_t chunkBytes = uint64_t(chunkBlocks_) * fftSize_ * 8ull;
      const bool lut = ClutterPipeline::twiddleLut(context.candidate.properties.vendorID);
      fftBufA_ = std::make_unique<Buffer>(context, chunkBytes, local);
      chunkPlanA_ = std::make_unique<Plan>(context, *fftBufA_, fftSize_, chunkBlocks_, lut);

      if (batchBcRequested && useFftGram_) {
        const uint64_t bcBytes = 2ull * chunkBytes;
        const bool limitsOk = bcBytes <= context.candidate.properties.limits.maxStorageBufferRange &&
                              uint64_t(chunkBlocks_) * 2ull * fftSize_ <= uint64_t(UINT32_MAX);
        if (limitsOk) {
          try {
            auto bcBuf = std::make_unique<Buffer>(context, bcBytes, local);
            auto bcPlan = std::make_unique<Plan>(context, *bcBuf, fftSize_, 2u * chunkBlocks_, lut);
            if (!forceFallbackBatchBc && Plan::sameSchedule(*bcPlan, *chunkPlanA_)) {
              batchBcActive_ = true;
              fftBufB_ = std::move(bcBuf);
              chunkPlanBC_ = std::move(bcPlan);
              std::cerr << "VW_OPT_SPARSE_BATCH_BC active=1 fft=" << fftSize_
                        << " chunk_blocks=" << chunkBlocks_ << " bc_batches=" << (2u * chunkBlocks_)
                        << " twiddle_lut=" << (lut ? 1 : 0) << '\n';
            } else {
              std::cerr << "VW_OPT_SPARSE_BATCH_BC active=0 reason="
                        << (forceFallbackBatchBc ? "forced_fallback" : "divergent_vkfft_schedule")
                        << " fft=" << fftSize_ << " chunk_blocks=" << chunkBlocks_ << '\n';
            }
          } catch (const std::exception& e) {
            batchBcActive_ = false;
            chunkPlanBC_.reset();
            std::cerr << "VW_OPT_SPARSE_BATCH_BC active=0 reason=fallback error=" << e.what() << '\n';
          }
        } else {
          std::cerr << "VW_OPT_SPARSE_BATCH_BC active=0 reason=limits fft=" << fftSize_
                    << " chunk_blocks=" << chunkBlocks_ << " bc_bytes=" << bcBytes << '\n';
        }
      }

      if (!batchBcActive_) {
        fftBufB_ = std::make_unique<Buffer>(context, chunkBytes, local);
        if (useFftGram_) {
          fftBufC_ = std::make_unique<Buffer>(context, chunkBytes, local);
        }
        chunkPlanB_ = std::make_unique<Plan>(context, *fftBufB_, fftSize_, chunkBlocks_, lut);
        if (useFftGram_) {
          chunkPlanC_ = std::make_unique<Plan>(context, *fftBufC_, fftSize_, chunkBlocks_, lut);
        }
      }

      if (tailRequested) {
        const uint32_t rem = numBlocks_ % chunkBlocks_;
        if (rem > 0u) {
          try {
            auto tA = std::make_unique<Plan>(context, *fftBufA_, fftSize_, rem, lut);
            std::unique_ptr<Plan> tB, tC, tBC;
            bool schedOk = !forceFallbackTail && Plan::sameSchedule(*tA, *chunkPlanA_);
            if (schedOk) {
              if (batchBcActive_) {
                tBC = std::make_unique<Plan>(context, *fftBufB_, fftSize_, 2u * rem, lut);
                schedOk = Plan::sameSchedule(*tBC, *chunkPlanA_) && Plan::sameSchedule(*tBC, *chunkPlanBC_);
              } else {
                tB = std::make_unique<Plan>(context, *fftBufB_, fftSize_, rem, lut);
                schedOk = Plan::sameSchedule(*tB, *chunkPlanB_);
                if (schedOk && useFftGram_) {
                  tC = std::make_unique<Plan>(context, *fftBufC_, fftSize_, rem, lut);
                  schedOk = Plan::sameSchedule(*tC, *chunkPlanC_);
                }
              }
            }
            if (schedOk) {
              tailPlanActive_ = true;
              tailBlocks_ = rem;
              tailPlanA_ = std::move(tA);
              tailPlanB_ = std::move(tB);
              tailPlanC_ = std::move(tC);
              tailPlanBC_ = std::move(tBC);
              std::cerr << "VW_OPT_SPARSE_TAIL active=1 fft=" << fftSize_
                        << " blocks=" << numBlocks_ << " chunk_blocks=" << chunkBlocks_
                        << " tail_blocks=" << rem << " batch_bc=" << (batchBcActive_ ? 1 : 0) << '\n';
            } else {
              std::cerr << "VW_OPT_SPARSE_TAIL active=0 reason="
                        << (forceFallbackTail ? "forced_fallback" : "divergent_vkfft_schedule")
                        << " fft=" << fftSize_ << " blocks=" << numBlocks_
                        << " chunk_blocks=" << chunkBlocks_ << " tail_blocks=" << rem << '\n';
            }
          } catch (const std::exception& e) {
            tailPlanActive_ = false;
            tailBlocks_ = 0u;
            tailPlanA_.reset();
            tailPlanB_.reset();
            tailPlanC_.reset();
            tailPlanBC_.reset();
            std::cerr << "VW_OPT_SPARSE_TAIL active=0 reason=fallback error=" << e.what() << '\n';
          }
        } else {
          std::cerr << "VW_OPT_SPARSE_TAIL active=0 reason=no_tail fft=" << fftSize_
                    << " blocks=" << numBlocks_ << " chunk_blocks=" << chunkBlocks_ << '\n';
        }
      }

      accBuf_ = std::make_unique<Buffer>(context, uint64_t(corrBatches_) * fftSize_ * 16ull, local);
      corrBuf_ = std::make_unique<Buffer>(context, uint64_t(corrBatches_) * fftSize_ * 8ull, local);
      corrIfftPlan_ = std::make_unique<Plan>(context, *corrBuf_, fftSize_, corrBatches_, lut);

      std::vector<Buffer*> baseFftBindings{
        &refF64, &survF32, fftBufA_.get(), fftBufB_.get(),
        fftBufC_ ? fftBufC_.get() : fftBufA_.get(),
        accBuf_.get(), corrBuf_.get()
      };

      const bool earlyInitFaultInjected =
          faultInject.failEarlySelectShader || faultInject.failEarlySelectRetainABind;
      if (earlySelectRequested) {
        if (!autoSelect_) {
          std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=explicit_lags H=" << halfSpan_ << '\n';
        } else if (!useFftGram_) {
          std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=no_fft_gram samples=" << samples_ << '\n';
        } else if (forceFallbackEarlySelect) {
          std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=forced_fallback H=" << halfSpan_ << '\n';
        } else if (!context.conditionalRendering && !earlyInitFaultInjected) {
          std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=no_conditional_rendering H=" << halfSpan_ << '\n';
        } else {
#ifdef VK_EXT_conditional_rendering
          const uint32_t prePlanes = 2u * halfSpan_;
          const uint32_t defPlanes = 2u * halfSpan_ + 2u;
          const uint32_t requiredStorageBindings = earlyVerify_ ? 9u : 8u;
          const uint64_t corrWorkBytes = uint64_t(defPlanes) * fftSize_ * 8ull;
          const bool bindingsOk =
              context.candidate.properties.limits.maxPerStageDescriptorStorageBuffers >= requiredStorageBindings;
          const bool corrLimitsOk =
              bindingsOk &&
              corrWorkBytes <= context.candidate.properties.limits.maxStorageBufferRange &&
              uint64_t(defPlanes) * fftSize_ <= uint64_t(UINT32_MAX);
          if (corrLimitsOk) {
            try {
              // Build every optional early-select resource (buffers, IFFT plans, specialized shader,
              // and retained-A descriptor bindings) into local temporaries before committing.
              // Baseline corrIfftPlan_ stays intact until every optional step succeeds.
              auto cWork = std::make_unique<Buffer>(context, corrWorkBytes, local);
              auto preIfft = std::make_unique<Plan>(context, *cWork, fftSize_, prePlanes, lut);
              auto defIfft = std::make_unique<Plan>(context, *cWork, fftSize_, defPlanes, lut);
              if (Plan::sameSchedule(*preIfft, *corrIfftPlan_, true) &&
                  Plan::sameSchedule(*defIfft, *corrIfftPlan_, true)) {
                const VkBufferUsageFlags predExtraUsage = context.conditionalRendering
                    ? VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT
                    : VkBufferUsageFlags(0u);
                auto predBuf = std::make_unique<Buffer>(context, 16ull, local, 0u, predExtraUsage);
                std::unique_ptr<Buffer> witBuf;
                if (earlyVerify_) {
                  witBuf = std::make_unique<Buffer>(context, 16ull, local);
                }
                std::unique_ptr<Buffer> cacheA;
                bool retainA = false;
                const uint64_t cacheAElems = uint64_t(numBlocks_) * fftSize_;
                const uint64_t cacheABytes = cacheAElems * 8ull;
                if (!retainADisabled &&
                    cacheAElems <= uint64_t(UINT32_MAX) &&
                    cacheABytes <= context.candidate.properties.limits.maxStorageBufferRange) {
                  try {
                    cacheA = std::make_unique<Buffer>(context, cacheABytes, local);
                    retainA = true;
                  } catch (const std::exception&) {
                    cacheA.reset();
                    retainA = false;
                  }
                }
                std::vector<Buffer*> earlyFftBindings = baseFftBindings;
                earlyFftBindings.push_back(cWork.get());
                if (earlyVerify_) {
                  earlyFftBindings.push_back(witBuf.get());
                }
                const std::string earlyFftSrc = fftPackAccumShaderSource(
                    packedReference, batchBcActive_, true, earlyVerify_);
                if (faultInject.failEarlySelectShader) {
                  throw std::runtime_error("Injected early-select specialized shader creation failure");
                }
                auto earlyFftK = std::make_unique<Kernel>(
                    context, earlyFftSrc.c_str(), earlyFftBindings, sizeof(FftPush), nullptr,
                    retainA ? 2u : 1u);
                if (retainA) {
                  if (faultInject.failEarlySelectRetainABind) {
                    throw std::runtime_error("Injected early-select retained-A descriptor binding failure");
                  }
                  auto slot1Bindings = earlyFftBindings;
                  slot1Bindings[2] = cacheA.get();
                  earlyFftK->bindBuffersSlot(1u, slot1Bindings);
                }
                if (!context.conditionalRendering) {
                  throw std::runtime_error("VK_EXT_conditional_rendering unavailable");
                }
                // Transactional commit (all operations below are noexcept).
                earlySelectActive_ = true;
                earlyRetainA_ = retainA;
                corrWorkBuf_ = std::move(cWork);
                corrIfftPrePlan_ = std::move(preIfft);
                corrIfftDefPlan_ = std::move(defIfft);
                predicateBuf_ = std::move(predBuf);
                witnessBuf_ = std::move(witBuf);
                fftCacheA_ = std::move(cacheA);
                fftK_ = std::move(earlyFftK);
                corrIfftPlan_.reset();
                std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=1 predication=vk_ext_conditional_rendering"
                          << " H=" << halfSpan_ << " pre_planes=" << prePlanes << " def_planes=" << defPlanes
                          << " retain_a=" << (earlyRetainA_ ? 1 : 0)
                          << " retain_a_bytes=" << (fftCacheA_ ? fftCacheA_->bytes : 0ull)
                          << " batch_bc=" << (batchBcActive_ ? 1 : 0)
                          << " tail=" << (tailPlanActive_ ? 1 : 0) << '\n';
              } else {
                std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=divergent_vkfft_schedule"
                          << " fft=" << fftSize_ << " H=" << halfSpan_ << '\n';
              }
            } catch (const std::exception& e) {
              earlySelectActive_ = false;
              earlyRetainA_ = false;
              corrWorkBuf_.reset();
              corrIfftPrePlan_.reset();
              corrIfftDefPlan_.reset();
              predicateBuf_.reset();
              witnessBuf_.reset();
              fftCacheA_.reset();
              fftK_.reset();
              std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=fallback error=" << e.what() << '\n';
            }
          } else {
            std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=limits corr_work_bytes=" << corrWorkBytes << '\n';
          }
#else
          std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=header_unsupported H=" << halfSpan_ << '\n';
#endif
        }
      }

      if (!fftK_) {
        const std::string fftSrc = fftPackAccumShaderSource(
            packedReference, batchBcActive_, false, false);
        fftK_ = std::make_unique<Kernel>(
            context, fftSrc.c_str(), baseFftBindings, sizeof(FftPush), nullptr, 1u);
      }
      std::cerr << "VW_SPARSE batch_bc=" << batchBcActive_ << " tail=" << tailPlanActive_
                << " early_select=" << earlySelectActive_ << " retain_a=" << earlyRetainA_
                << " early_verify=" << (earlySelectActive_ && earlyVerify_)
                << " samples=" << samples_ << " hop=" << hop_ << " blocks=" << numBlocks_
                << " H=" << halfSpan_ << " lag=" << effMinLag_ << ".." << effMaxLag_ << "\n";
    } else {
      if (earlySelectRequested) {
        std::cerr << "VW_OPT_SPARSE_EARLY_SELECT active=0 reason=no_fft_pass samples=" << samples_ << '\n';
      }
      corrBuf_ = std::make_unique<Buffer>(context, 64ull, local);
    }

    if (statsEnabled_) {
      constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
      constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
      stateReadbackBuf_ = std::make_unique<Buffer>(context, 64ull * 4ull, hostVis, hostPref);
      if (earlySelectActive_ && earlyVerify_) {
        witnessReadbackBuf_ = std::make_unique<Buffer>(context, 16ull, hostVis, hostPref);
        if (context.pipelineStatisticsQuery || faultInject.failPipelineStatsQueryPool) {
          try {
            if (faultInject.failPipelineStatsQueryPool) {
              throw std::runtime_error("Injected Sparse ECA-CD pipeline statistics pool failure");
            }
            VkQueryPoolCreateInfo pci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            pci.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            pci.queryCount = 1u;
            pci.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
            pipelineStatsPool_ = QueryPoolOwner(context, pci, "Sparse ECA-CD pipeline statistics pool");
          } catch (const std::exception& e) {
            pipelineStatsPool_.reset();
            std::cerr << "VW_OPT_SPARSE_EARLY_VERIFY pipeline_stats active=0 reason=fallback error="
                      << e.what() << '\n';
          }
        }
      }
      if (context.timestampValidBits > 0u || faultInject.failTimestampQueryPool) {
        const uint32_t numChunks = needFftPass_ ? ((numBlocks_ + chunkBlocks_ - 1u) / chunkBlocks_) : 0u;
        const uint32_t perChunk = needFftPass_
            ? (earlySelectActive_
                   ? ((earlyRetainA_ ? 2u : 4u) + numDoppler_ * 3u)
                   : (2u + numDoppler_ * 3u))
            : 0u;
        const uint32_t postChunkFftMarks = needFftPass_ ? (earlySelectActive_ ? 4u : 2u) : 0u;
        const uint32_t cap = 2u + numChunks * perChunk + postChunkFftMarks + (autoSelect_ ? 1u : 0u) + 3u;
        try {
          if (faultInject.failTimestampQueryPool) {
            throw std::runtime_error("Injected Sparse ECA-CD timestamp pool failure");
          }
          VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
          qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
          qci.queryCount = cap;
          queryPool_ = QueryPoolOwner(context, qci, "Sparse ECA-CD timestamp pool");
          queryCapacity_ = cap;
        } catch (const std::exception& e) {
          queryPool_.reset();
          queryCapacity_ = 0u;
          std::cerr << "VW_OPT_SPARSE_STATS timestamp_pool active=0 reason=fallback error="
                    << e.what() << '\n';
        }
      }
    }

    lagEnergyBuf_ = std::make_unique<Buffer>(context, std::max<uint64_t>(64ull, uint64_t(spanCount_) * 4ull), local);
    normalBuf_ = std::make_unique<Buffer>(context, uint64_t(maxTriSize_) * 16ull, local);
    rhsBuf_ = std::make_unique<Buffer>(context, uint64_t(maxBasis_) * 16ull, local);
    cholWorkBuf_ = std::make_unique<Buffer>(context, (uint64_t(maxBasis_) * maxBasis_ + 3ull * maxBasis_) * 16ull, local);
    weightsBuf_ = std::make_unique<Buffer>(context, uint64_t(maxBasis_) * 8ull, local);
    energyPartialsBuf_ = std::make_unique<Buffer>(context, uint64_t(energyGroups_) * 2ull * 16ull, local);

    const std::string asmSrc = selectAndAssembleShaderSource(statsEnabled_);
    assembleK_ = std::make_unique<Kernel>(
      context, asmSrc.c_str(),
      std::vector<Buffer*>{&refF64, &survF32, corrBuf_.get(), lagEnergyBuf_.get(),
                           stateBuf_.get(), normalBuf_.get(), rhsBuf_.get()},
      sizeof(AssemblePush));

    const std::string cholSrc = choleskyShaderSource();
    cholK_ = std::make_unique<Kernel>(
      context, cholSrc.c_str(),
      std::vector<Buffer*>{normalBuf_.get(), rhsBuf_.get(), cholWorkBuf_.get(),
                           weightsBuf_.get(), stateBuf_.get()},
      sizeof(CholPush));

    // Reuse dead fftCacheA_ or fftBufA_ as reversible residual scratch when large enough;
    // otherwise allocate dedicated residualBuf_ of samples_ complex floats so survF32 is never
    // mutated prior to acceptance.
    const uint64_t residualBytes = uint64_t(samples_) * 8ull;
    Buffer* scratchPtr = nullptr;
    if (fftCacheA_ && fftCacheA_->bytes >= residualBytes) {
      scratchPtr = fftCacheA_.get();
    } else if (fftBufA_ && fftBufA_->bytes >= residualBytes) {
      scratchPtr = fftBufA_.get();
    } else {
      residualBuf_ = std::make_unique<Buffer>(context, residualBytes, local);
      scratchPtr = residualBuf_.get();
    }
    residualOutPtr_ = scratchPtr;

    const std::string appSrc = applyGuardShaderSource(packedReference);
    applyK_ = std::make_unique<Kernel>(
      context, appSrc.c_str(),
      std::vector<Buffer*>{&refF64, &survF32, weightsBuf_.get(), stateBuf_.get(),
                           energyPartialsBuf_.get(), scratchPtr},
      sizeof(ApplyPush));

    // Initialize stateBuf (and upload explicit lags if configured).
    std::array<uint32_t, 64> initState{};
    if (!autoSelect_) {
      initState[0] = uint32_t(config_.explicitLags.size());
      initState[1] = initState[0] * numDoppler_;
      for (size_t k = 0; k < config_.explicitLags.size(); ++k) {
        initState[4u + k] = uint32_t(config_.explicitLags[k]);
      }
    }
    gpu_reference::CommandOwner init(context);
    init.allocate();
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(init.command, &bi), "Sparse ECA-CD state init");
    vkCmdUpdateBuffer(init.command, stateBuf_->handle, 0, sizeof(initState), initState.data());
    barrier(init.command);
    check(vkEndCommandBuffer(init.command), "Sparse ECA-CD state init");
    if (faultInject.failPostQueryPoolInit) {
      throw std::runtime_error("Injected Sparse ECA-CD post-query-pool init submit failure");
    }
    gpu_reference::submitAndWait(context, init.command, "Sparse ECA-CD state init");
  }

  ~Stage() = default;
  Stage(const Stage&) = delete;
  Stage& operator=(const Stage&) = delete;

  Buffer& stateBuffer() { return *stateBuf_; }
  Buffer& residualBuffer() { return *residualOutPtr_; }
  Buffer& corrBuffer() { return *corrBuf_; }
  Buffer& weightsBuffer() { return *weightsBuf_; }
  bool statsEnabled() const noexcept { return statsEnabled_; }
  bool hasTimestampQueryPool() const noexcept { return bool(queryPool_); }
  bool hasPipelineStatsQueryPool() const noexcept { return bool(pipelineStatsPool_); }
  bool batchBcActive() const noexcept { return batchBcActive_; }
  bool tailPlanActive() const noexcept { return tailPlanActive_; }
  bool earlySelectActive() const noexcept { return earlySelectActive_; }
  bool earlyRetainA() const noexcept { return earlyRetainA_; }
  uint32_t tailBlocks() const noexcept { return tailBlocks_; }
  uint32_t fftSize() const noexcept { return fftSize_; }
  uint32_t numBlocks() const noexcept { return numBlocks_; }
  uint32_t chunkBlocks() const noexcept { return chunkBlocks_; }
  uint32_t forwardPlanAppendsPerCall() const noexcept { return forwardPlanAppends_; }
  uint32_t forwardTransformsPerCall() const noexcept { return forwardTransforms_; }
  uint32_t earlyPreForwardTransforms() const noexcept { return earlyPreForwardTransforms_; }
  uint32_t earlyDeferredForwardTransforms() const noexcept { return earlyDefForwardTransforms_; }
  const std::array<uint64_t, Config::kMaxLags + 1u>& kHistogram() const noexcept { return kHistogram_; }
  uint64_t statsSamples() const noexcept { return statsSamples_; }

  bool readStatsAfterFence(SubstepTiming& out) {
    out = {};
    if (!statsEnabled_ || noop_ || context_.strictSignalInterval) return false;
    out.earlySelectActive = earlySelectActive_;
    out.earlyRetainA = earlyRetainA_;
    if (stateReadbackBuf_) {
      stateReadbackBuf_->invalidate(0u, 64u * 4u);
      uint32_t st[64]{};
      std::memcpy(st, stateReadbackBuf_->mapped, sizeof(st));
      out.kValid = true;
      out.selectedK = st[0];
      out.solvedOk = (st[2] != 0u);
      out.rollback = (st[3] != 0u);
      const uint32_t clampedK = std::min<uint32_t>(st[0], Config::kMaxLags);
      for (uint32_t k = 0u; k < clampedK; ++k) {
        out.selectedLags[k] = static_cast<int32_t>(st[4u + k]);
      }
      std::memcpy(&out.medianEnergy, &st[36], sizeof(float));
      std::memcpy(&out.maxLagEnergy, &st[37], sizeof(float));
      std::memcpy(&out.minPickedEnergy, &st[38], sizeof(float));
      std::memcpy(&out.thresholdEnergy, &st[39], sizeof(float));
      if (out.medianEnergy > 0.0f) {
        out.ridgeToMedianMax = out.maxLagEnergy / out.medianEnergy;
        if (clampedK > 0u) {
          out.ridgeToMedianMinPicked = out.minPickedEnergy / out.medianEnergy;
        }
      }
      kHistogram_[clampedK] += 1u;
      ++statsSamples_;
    }
    if (witnessReadbackBuf_) {
      witnessReadbackBuf_->invalidate(0u, 16u);
      uint32_t w[4]{};
      std::memcpy(w, witnessReadbackBuf_->mapped, sizeof(w));
      out.deferredWitnessValid = true;
      out.deferredPackDispatches = w[0];
      out.deferredScatterDispatches = w[1];
    }
    if (pipelineStatsPool_ && pipelineStatsRecorded_) {
      uint64_t inv = 0u;
      const VkResult pr = vkGetQueryPoolResults(
          context_.device, pipelineStatsPool_.handle, 0u, 1u,
          sizeof(inv), &inv, sizeof(inv),
          VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
      if (pr == VK_SUCCESS) {
        out.deferredInvocationsValid = true;
        out.deferredComputeInvocations = inv;
      }
    }
    if (queryPool_ && queryCount_ >= 2u &&
        intervalBuckets_.size() + 1u == queryCount_) {
      std::vector<uint64_t> ticks(queryCount_, 0u);
      const VkResult r = vkGetQueryPoolResults(
          context_.device, queryPool_.handle, 0u, queryCount_,
          ticks.size() * sizeof(uint64_t), ticks.data(), sizeof(uint64_t),
          VK_QUERY_RESULT_64_BIT);
      if (r == VK_SUCCESS) {
        const uint64_t mask = (context_.timestampValidBits == 64u)
            ? UINT64_MAX
            : ((uint64_t(1) << context_.timestampValidBits) - 1u);
        const double period = double(context_.candidate.properties.limits.timestampPeriod);
        std::array<uint64_t, 9> bucketTicks{};
        for (size_t i = 0; i < intervalBuckets_.size(); ++i) {
          const uint64_t dt = (ticks[i + 1u] - ticks[i]) & mask;
          bucketTicks[static_cast<size_t>(intervalBuckets_[i])] += dt;
        }
        const auto toNs = [period](uint64_t t) -> uint64_t {
          return static_cast<uint64_t>(double(t) * period + 0.5);
        };
        out.packRefNs = toNs(bucketTicks[static_cast<size_t>(Bucket::PackRef)]);
        out.packBcNs = toNs(bucketTicks[static_cast<size_t>(Bucket::PackBc)]);
        out.fftFwdNs = toNs(bucketTicks[static_cast<size_t>(Bucket::FftFwd)]);
        out.xspecAccNs = toNs(bucketTicks[static_cast<size_t>(Bucket::XspecAcc)]);
        out.corrIfftNs = toNs(bucketTicks[static_cast<size_t>(Bucket::CorrIfft)]);
        out.rankSelectNs = toNs(bucketTicks[static_cast<size_t>(Bucket::RankSelect)]);
        out.gramRhsNs = toNs(bucketTicks[static_cast<size_t>(Bucket::GramRhs)]);
        out.solveNs = toNs(bucketTicks[static_cast<size_t>(Bucket::Solve)]);
        out.subtractNs = toNs(bucketTicks[static_cast<size_t>(Bucket::Subtract)]);
        out.totalNs = toNs((ticks[queryCount_ - 1u] - ticks[0]) & mask);
        out.tsValid = true;
      }
    }
    return out.kValid || out.tsValid;
  }

  void append(VkCommandBuffer cb, bool copyBackToSurv = true) {
    if (noop_) return;

    const bool recordTs = bool(queryPool_);
    uint32_t qIdx = 0u;
    if (recordTs) {
      intervalBuckets_.clear();
      intervalBuckets_.reserve(queryCapacity_);
      vkCmdResetQueryPool(cb, queryPool_.handle, 0u, queryCapacity_);
      vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool_.handle, qIdx++);
    }
    auto mark = [&](Bucket b) {
      if (recordTs && qIdx < queryCapacity_) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_.handle, qIdx++);
        intervalBuckets_.push_back(b);
      }
    };

    // Reset solvedOk / rollback flags (preserve explicitLags if !autoSelect_).
    vkCmdFillBuffer(cb, stateBuf_->handle, 8u, 8u, 0u);
    if (needFftPass_) {
      vkCmdFillBuffer(cb, accBuf_->handle, 0u, accBuf_->bytes, 0u);
    }
    if (witnessBuf_) {
      vkCmdFillBuffer(cb, witnessBuf_->handle, 0u, witnessBuf_->bytes, 0u);
    }
    pipelineStatsRecorded_ = false;
    if (pipelineStatsPool_) {
      vkCmdResetQueryPool(cb, pipelineStatsPool_.handle, 0u, 1u);
    }
    barrier(cb);
    mark(Bucket::PackRef);

    uint32_t planAppends = 0u;
    uint32_t fwdTransforms = 0u;
    uint32_t preFwdTransforms = 0u;
    uint32_t defFwdTransforms = 0u;
    const uint32_t minRatioBits = f32Bits(float(config_.minRidgeToMedianRatio));

    if (earlySelectActive_) {
#ifdef VK_EXT_conditional_rendering
      // Exact two-stage early selection with GPU-side VK_EXT_conditional_rendering predication.
      // Stage 1 (unconditional): A + 2*H non-static surveillance rows -> corrS[d != H] -> select K.
      // Stage 2 (predicated on K != 0): deferred static S[H] + all 2*H+1 reference rows R[0..2H].
      const uint32_t invFftBits = f32Bits(1.0f / float(fftSize_));
      std::array<std::pair<uint32_t, uint32_t>, Config::kMaxDopplerHalfSpanBins> prePairs{};
      {
        std::array<uint32_t, 2u * Config::kMaxDopplerHalfSpanBins> preRows{};
        uint32_t nPre = 0u;
        for (uint32_t d = 0u; d < numDoppler_; ++d) {
          if (d != halfSpan_) preRows[nPre++] = d;
        }
        for (uint32_t p = 0u; p < halfSpan_; ++p) {
          prePairs[p] = {preRows[2u * p], preRows[2u * p + 1u]};
        }
      }
      std::array<std::pair<uint32_t, uint32_t>, Config::kMaxDopplerHalfSpanBins + 1u> defPairs{};
      {
        std::array<uint32_t, 2u * Config::kMaxDopplerHalfSpanBins + 2u> defRows{};
        uint32_t nDef = 0u;
        defRows[nDef++] = halfSpan_;
        for (uint32_t q = 0u; q < numDoppler_; ++q) {
          defRows[nDef++] = numDoppler_ + q;
        }
        for (uint32_t p = 0u; p <= halfSpan_; ++p) {
          defPairs[p] = {defRows[2u * p], defRows[2u * p + 1u]};
        }
      }

      auto runPairForwardFft = [&](bool useTail, uint32_t activeBlocks, bool isDeferred) {
        if (batchBcActive_) {
          if (useTail && tailPlanBC_) {
            tailPlanBC_->append(cb, -1);
          } else {
            chunkPlanBC_->append(cb, -1);
          }
          ++planAppends;
          fwdTransforms += 2u * activeBlocks;
          if (isDeferred) defFwdTransforms += 2u * activeBlocks;
          else preFwdTransforms += 2u * activeBlocks;
        } else {
          if (useTail && tailPlanB_) {
            tailPlanB_->append(cb, -1);
          } else {
            chunkPlanB_->append(cb, -1);
          }
          ++planAppends;
          fwdTransforms += activeBlocks;
          if (isDeferred) defFwdTransforms += activeBlocks;
          else preFwdTransforms += activeBlocks;
          if (useTail && tailPlanC_) {
            tailPlanC_->append(cb, -1);
          } else {
            chunkPlanC_->append(cb, -1);
          }
          ++planAppends;
          fwdTransforms += activeBlocks;
          if (isDeferred) defFwdTransforms += activeBlocks;
          else preFwdTransforms += activeBlocks;
        }
      };

      // Stage 1: A + non-static S pairs.
      for (uint32_t b0 = 0u; b0 < numBlocks_; b0 += chunkBlocks_) {
        const uint32_t cnt = std::min(chunkBlocks_, numBlocks_ - b0);
        const bool useTail = tailPlanActive_ && (cnt == tailBlocks_);
        const uint32_t activeBlocks = useTail ? tailBlocks_ : chunkBlocks_;
        const uint32_t packCount = activeBlocks * fftSize_;
        const FftPush packRefP{packCount, 0u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                               halfSpan_, 1u, invFftBits, refOffset_, 0u, 0u, 0u, 0u};
        fftK_->appendWide(cb, packRefP, packCount, 1u, 0u);
        computeBarrier(cb);
        mark(Bucket::PackRef);

        if (useTail && tailPlanA_) {
          tailPlanA_->append(cb, -1);
        } else {
          chunkPlanA_->append(cb, -1);
        }
        ++planAppends;
        fwdTransforms += activeBlocks;
        preFwdTransforms += activeBlocks;
        if (earlyRetainA_) {
          VkMemoryBarrier toCopy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          toCopy.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          toCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
          vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 1, &toCopy, 0, nullptr, 0, nullptr);
          VkBufferCopy cpA{0u, uint64_t(b0) * fftSize_ * 8ull, uint64_t(cnt) * fftSize_ * 8ull};
          vkCmdCopyBuffer(cb, fftBufA_->handle, fftCacheA_->handle, 1u, &cpA);
          VkMemoryBarrier fromCopy{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          fromCopy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          fromCopy.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 1, &fromCopy, 0, nullptr, 0, nullptr);
        } else {
          computeBarrier(cb);
        }
        mark(Bucket::FftFwd);

        for (uint32_t p = 0u; p < halfSpan_; ++p) {
          const uint32_t r0 = prePairs[p].first;
          const uint32_t r1 = prePairs[p].second;
          const FftPush packPairP{packCount, 6u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                                  halfSpan_, 1u, invFftBits, refOffset_, 0u, r0, r1, 0u};
          fftK_->appendWide(cb, packPairP, packCount, 1u, 0u);
          computeBarrier(cb);
          mark(Bucket::PackBc);

          runPairForwardFft(useTail, activeBlocks, false);
          computeBarrier(cb);
          mark(Bucket::FftFwd);

          const FftPush accPairP{fftSize_, 7u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                                 halfSpan_, 1u, batchBcActive_ ? packCount : invFftBits,
                                 refOffset_, 0u, r0, r1, 0u};
          fftK_->appendWide(cb, accPairP, fftSize_, 1u, 0u);
          computeBarrier(cb);
          mark(Bucket::XspecAcc);
        }
      }

      const uint32_t preCopyCount = (2u * halfSpan_) * fftSize_;
      const FftPush preCopyP{preCopyCount, 8u, samples_, fftSize_, hop_, padLeft_, 0u, 0u,
                             halfSpan_, 1u, invFftBits, refOffset_, 0u, 0u, 0u, 0u};
      fftK_->appendWide(cb, preCopyP, preCopyCount, 1u, 0u);
      computeBarrier(cb);
      mark(Bucket::XspecAcc);

      corrIfftPrePlan_->append(cb, 1);
      computeBarrier(cb);
      const FftPush preScatP{preCopyCount, 9u, samples_, fftSize_, hop_, padLeft_, 0u, 0u,
                             halfSpan_, 1u, invFftBits, refOffset_, 0u, 0u, 0u, 0u};
      fftK_->appendWide(cb, preScatP, preCopyCount, 1u, 0u);
      computeBarrier(cb);
      mark(Bucket::CorrIfft);

      // Exact current-CPI lag energy & top-K selection (excludes static 0 Hz).
      const AssemblePush eP{spanCount_, 0u, samples_, fftSize_, halfSpan_, maxLagsCap_,
                            spanCount_, minRatioBits, effMinLag_, maxTriSize_, refOffset_, 0u};
      assembleK_->appendWide(cb, eP, spanCount_);
      computeBarrier(cb);

      const AssemblePush selP{128u, 1u, samples_, fftSize_, halfSpan_, maxLagsCap_,
                              spanCount_, minRatioBits, effMinLag_, maxTriSize_, refOffset_, 0u};
      assembleK_->appendWide(cb, selP, 128u);
      {
        // Synchronize selection write st[0] -> predicate copy & subsequent compute reads.
        VkMemoryBarrier toPred{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        toPred.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toPred.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &toPred, 0, nullptr, 0, nullptr);
        VkBufferCopy predCopy{0u, 0u, 4u};
        vkCmdCopyBuffer(cb, stateBuf_->handle, predicateBuf_->handle, 1u, &predCopy);
        VkMemoryBarrier predReady{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        predReady.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        predReady.dstAccessMask = VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT,
                             0, 1, &predReady, 0, nullptr, 0, nullptr);
      }
      mark(Bucket::RankSelect);

      // Stage 2 (device-predicated on predicateBuf_[0] = selectedK != 0).
      // predicateBuf_ is NEVER modified inside this scope.
      if (pipelineStatsPool_) {
        vkCmdBeginQuery(cb, pipelineStatsPool_.handle, 0u, 0u);
        pipelineStatsRecorded_ = true;
      }
      VkConditionalRenderingBeginInfoEXT condBegin{
        VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT};
      condBegin.buffer = predicateBuf_->handle;
      condBegin.offset = 0u;
      condBegin.flags = 0u;
      context_.cmdBeginConditionalRendering(cb, &condBegin);

      for (uint32_t b0 = 0u; b0 < numBlocks_; b0 += chunkBlocks_) {
        const uint32_t cnt = std::min(chunkBlocks_, numBlocks_ - b0);
        const bool useTail = tailPlanActive_ && (cnt == tailBlocks_);
        const uint32_t activeBlocks = useTail ? tailBlocks_ : chunkBlocks_;
        const uint32_t packCount = activeBlocks * fftSize_;
        if (!earlyRetainA_) {
          const FftPush packRefP{packCount, 0u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                                 halfSpan_, 1u, invFftBits, refOffset_, 0u, 0u, 0u, 0u};
          fftK_->appendWide(cb, packRefP, packCount, 1u, 0u);
          computeBarrier(cb);
          mark(Bucket::PackRef);

          if (useTail && tailPlanA_) {
            tailPlanA_->append(cb, -1);
          } else {
            chunkPlanA_->append(cb, -1);
          }
          ++planAppends;
          fwdTransforms += activeBlocks;
          defFwdTransforms += activeBlocks;
          computeBarrier(cb);
          mark(Bucket::FftFwd);
        }

        const uint32_t accSlot = earlyRetainA_ ? 1u : 0u;
        const uint32_t aBase = earlyRetainA_ ? (b0 * fftSize_) : 0u;
        for (uint32_t p = 0u; p <= halfSpan_; ++p) {
          const uint32_t r0 = defPairs[p].first;
          const uint32_t r1 = defPairs[p].second;
          const FftPush packPairP{packCount, 6u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                                  halfSpan_, 1u, invFftBits, refOffset_, 0u, r0, r1, 1u};
          fftK_->appendWide(cb, packPairP, packCount, 1u, 0u);
          computeBarrier(cb);
          mark(Bucket::PackBc);

          runPairForwardFft(useTail, activeBlocks, true);
          computeBarrier(cb);
          mark(Bucket::FftFwd);

          const FftPush accPairP{fftSize_, 7u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                                 halfSpan_, 1u, batchBcActive_ ? packCount : invFftBits,
                                 refOffset_, 0u, r0, r1, aBase};
          fftK_->appendWide(cb, accPairP, fftSize_, 1u, accSlot);
          computeBarrier(cb);
          mark(Bucket::XspecAcc);
        }
      }

      const uint32_t defCopyCount = (2u * halfSpan_ + 2u) * fftSize_;
      const FftPush defCopyP{defCopyCount, 10u, samples_, fftSize_, hop_, padLeft_, 0u, 0u,
                             halfSpan_, 1u, invFftBits, refOffset_, 0u, 0u, 0u, 0u};
      fftK_->appendWide(cb, defCopyP, defCopyCount, 1u, 0u);
      computeBarrier(cb);
      mark(Bucket::XspecAcc);

      corrIfftDefPlan_->append(cb, 1);
      computeBarrier(cb);
      const FftPush defScatP{defCopyCount, 11u, samples_, fftSize_, hop_, padLeft_, 0u, 0u,
                             halfSpan_, 1u, invFftBits, refOffset_, 0u, 0u, 0u, 0u};
      fftK_->appendWide(cb, defScatP, defCopyCount, 1u, 0u);
      computeBarrier(cb);
      mark(Bucket::CorrIfft);

      context_.cmdEndConditionalRendering(cb);
      if (pipelineStatsPool_) {
        vkCmdEndQuery(cb, pipelineStatsPool_.handle, 0u);
      }
      // Order predicate read completion before any subsequent CPI writes predicateBuf_.
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 0, nullptr);
#endif
    } else {
      // 1. Exact per-sample modulated overlap-save FFT correlation for corrS (and corrR when useFftGram_).
      if (needFftPass_) {
        const uint32_t invFftBits = f32Bits(1.0f / float(fftSize_));
        for (uint32_t b0 = 0u; b0 < numBlocks_; b0 += chunkBlocks_) {
          const uint32_t cnt = std::min(chunkBlocks_, numBlocks_ - b0);
          const bool useTail = tailPlanActive_ && (cnt == tailBlocks_);
          const uint32_t activeBlocks = useTail ? tailBlocks_ : chunkBlocks_;
          const uint32_t packCount = activeBlocks * fftSize_;
          const FftPush packRefP{packCount, 0u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                                 halfSpan_, useFftGram_ ? 1u : 0u, invFftBits, refOffset_, 0u, 0u, 0u, 0u};
          fftK_->appendWide(cb, packRefP, packCount);
          computeBarrier(cb);
          mark(Bucket::PackRef);

          if (useTail && tailPlanA_) {
            tailPlanA_->append(cb, -1);
          } else {
            chunkPlanA_->append(cb, -1);
          }
          ++planAppends;
          fwdTransforms += activeBlocks;
          computeBarrier(cb);
          mark(Bucket::FftFwd);

          for (uint32_t d = 0u; d < numDoppler_; ++d) {
            const FftPush packModP{packCount, 1u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                                   halfSpan_, useFftGram_ ? 1u : 0u, invFftBits, refOffset_, d, 0u, 0u, 0u};
            fftK_->appendWide(cb, packModP, packCount);
            computeBarrier(cb);
            mark(Bucket::PackBc);

            if (batchBcActive_) {
              if (useTail && tailPlanBC_) {
                tailPlanBC_->append(cb, -1);
              } else {
                chunkPlanBC_->append(cb, -1);
              }
              ++planAppends;
              fwdTransforms += 2u * activeBlocks;
            } else {
              if (useTail && tailPlanB_) {
                tailPlanB_->append(cb, -1);
              } else {
                chunkPlanB_->append(cb, -1);
              }
              ++planAppends;
              fwdTransforms += activeBlocks;
              if (useFftGram_) {
                if (useTail && tailPlanC_) {
                  tailPlanC_->append(cb, -1);
                } else {
                  chunkPlanC_->append(cb, -1);
                }
                ++planAppends;
                fwdTransforms += activeBlocks;
              }
            }
            computeBarrier(cb);
            mark(Bucket::FftFwd);

            const FftPush accP{fftSize_, 2u, samples_, fftSize_, hop_, padLeft_, b0, cnt,
                               halfSpan_, useFftGram_ ? 1u : 0u,
                               batchBcActive_ ? packCount : invFftBits, refOffset_, d, 0u, 0u, 0u};
            fftK_->appendWide(cb, accP, fftSize_);
            computeBarrier(cb);
            mark(Bucket::XspecAcc);
          }
        }

        const uint32_t copyCount = corrBatches_ * fftSize_;
        const FftPush copyP{copyCount, 3u, samples_, fftSize_, hop_, padLeft_, 0u, 0u,
                            halfSpan_, useFftGram_ ? 1u : 0u, invFftBits, refOffset_, 0u, 0u, 0u, 0u};
        fftK_->appendWide(cb, copyP, copyCount);
        computeBarrier(cb);
        mark(Bucket::XspecAcc);

        corrIfftPlan_->append(cb, 1);
        computeBarrier(cb);
        mark(Bucket::CorrIfft);
      }

      // 2. Dynamic top-K lag selection on GPU.
      if (autoSelect_) {
        const AssemblePush eP{spanCount_, 0u, samples_, fftSize_, halfSpan_, maxLagsCap_,
                              spanCount_, minRatioBits, effMinLag_, maxTriSize_, refOffset_, 0u};
        assembleK_->appendWide(cb, eP, spanCount_);
        computeBarrier(cb);

        const AssemblePush selP{128u, 1u, samples_, fftSize_, halfSpan_, maxLagsCap_,
                                spanCount_, minRatioBits, effMinLag_, maxTriSize_, refOffset_, 0u};
        assembleK_->appendWide(cb, selP, 128u);
        computeBarrier(cb);
        mark(Bucket::RankSelect);
      }
    }

    forwardPlanAppends_ = planAppends;
    forwardTransforms_ = fwdTransforms;
    earlyPreForwardTransforms_ = preFwdTransforms;
    earlyDefForwardTransforms_ = defFwdTransforms;

    // 3. Assemble M x M Hermitian Gram matrix A (deduplicated over unique (k1, k2, dm)) and RHS b.
    const uint32_t asmMode = useFftGram_ ? 2u : 3u;
    const AssemblePush asmP{maxUniqueGram_, asmMode, samples_, fftSize_, halfSpan_, maxLagsCap_,
                            spanCount_, minRatioBits, effMinLag_, maxTriSize_, refOffset_, 0u};
    assembleK_->appendWide(cb, asmP, maxUniqueGram_);
    computeBarrier(cb);
    mark(Bucket::GramRhs);

    // 4. Single-workgroup parallel float-float Hermitian Cholesky solve.
    const CholPush cholP{128u, maxBasis_, f32Bits(float(config_.diagonalLoading)), 0u, 0u, 0u, 0u, 0u};
    cholK_->appendWide(cb, cholP, 128u);
    computeBarrier(cb);
    mark(Bucket::Solve);

    // 5. Evaluate residuals into scratch, reduce energy/finite guard, and optionally commit in-place.
    const ApplyPush subP{energyGroups_ * 128u, 0u, samples_, halfSpan_, energyGroups_, refOffset_, 0u, 0u};
    applyK_->appendWide(cb, subP, energyGroups_ * 128u);
    computeBarrier(cb);

    const ApplyPush redP{128u, 1u, samples_, halfSpan_, energyGroups_, refOffset_, 0u, 0u};
    applyK_->appendWide(cb, redP, 128u);
    computeBarrier(cb);

    if (copyBackToSurv) {
      const ApplyPush commitP{samples_, 2u, samples_, halfSpan_, energyGroups_, refOffset_, 0u, 0u};
      applyK_->appendWide(cb, commitP, samples_);
      computeBarrier(cb);
    }
    mark(Bucket::Subtract);

    if (recordTs) {
      queryCount_ = qIdx;
    }

    if (stateReadbackBuf_) {
      VkMemoryBarrier toXfer{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      toXfer.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      toXfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toXfer, 0, nullptr, 0, nullptr);
      VkBufferCopy stCopy{0u, 0u, 64u * 4u};
      vkCmdCopyBuffer(cb, stateBuf_->handle, stateReadbackBuf_->handle, 1u, &stCopy);
      if (witnessReadbackBuf_ && witnessBuf_) {
        VkBufferCopy witCopy{0u, 0u, 16u};
        vkCmdCopyBuffer(cb, witnessBuf_->handle, witnessReadbackBuf_->handle, 1u, &witCopy);
      }
      VkMemoryBarrier toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &toHost, 0, nullptr, 0, nullptr);
    }
  }

private:
  struct QueryPoolOwner {
    Context* context = nullptr;
    VkQueryPool handle = VK_NULL_HANDLE;

    QueryPoolOwner() = default;
    QueryPoolOwner(Context& ctx, const VkQueryPoolCreateInfo& ci, const char* label)
        : context(&ctx) {
      check(vkCreateQueryPool(ctx.device, &ci, nullptr, &handle), label);
    }
    ~QueryPoolOwner() { reset(); }
    QueryPoolOwner(const QueryPoolOwner&) = delete;
    QueryPoolOwner& operator=(const QueryPoolOwner&) = delete;
    QueryPoolOwner(QueryPoolOwner&& other) noexcept
        : context(other.context), handle(other.handle) {
      other.context = nullptr;
      other.handle = VK_NULL_HANDLE;
    }
    QueryPoolOwner& operator=(QueryPoolOwner&& other) noexcept {
      if (this != &other) {
        reset();
        context = other.context;
        handle = other.handle;
        other.context = nullptr;
        other.handle = VK_NULL_HANDLE;
      }
      return *this;
    }
    void reset() noexcept {
      if (context && handle != VK_NULL_HANDLE) {
        context->quarantine.retireQueryPool(context->device, handle);
      }
      handle = VK_NULL_HANDLE;
    }
    explicit operator bool() const noexcept { return handle != VK_NULL_HANDLE; }
  };

  enum class Bucket : uint8_t {
    PackRef = 0,
    PackBc = 1,
    FftFwd = 2,
    XspecAcc = 3,
    CorrIfft = 4,
    RankSelect = 5,
    GramRhs = 6,
    Solve = 7,
    Subtract = 8,
  };

  static uint32_t f32Bits(float v) {
    uint32_t u = 0u;
    std::memcpy(&u, &v, sizeof(u));
    return u;
  }

  Context& context_;
  Config config_{};
  uint32_t samples_ = 0u;
  uint32_t refOffset_ = 0u;
  uint32_t halfSpan_ = 2u;
  uint32_t numDoppler_ = 5u;
  uint32_t energyGroups_ = 1u;
  bool autoSelect_ = true;
  bool noop_ = false;
  bool statsEnabled_ = false;
  bool batchBcActive_ = false;
  bool tailPlanActive_ = false;
  bool earlySelectActive_ = false;
  bool earlyRetainA_ = false;
  bool earlyVerify_ = false;
  int32_t effMinLag_ = 0;
  int32_t effMaxLag_ = 0;
  uint32_t spanCount_ = 0u;
  uint32_t maxLagsCap_ = 0u;
  uint32_t maxBasis_ = 0u;
  uint32_t maxTriSize_ = 0u;
  uint32_t maxUniqueGram_ = 0u;
  uint32_t padLeft_ = 0u;
  bool useFftGram_ = false;
  bool needFftPass_ = false;
  uint32_t fftSize_ = 0u;
  uint32_t hop_ = 0u;
  uint32_t numBlocks_ = 0u;
  uint32_t chunkBlocks_ = 0u;
  uint32_t tailBlocks_ = 0u;
  uint32_t corrBatches_ = 0u;
  uint32_t forwardPlanAppends_ = 0u;
  uint32_t forwardTransforms_ = 0u;
  uint32_t earlyPreForwardTransforms_ = 0u;
  uint32_t earlyDefForwardTransforms_ = 0u;
  QueryPoolOwner queryPool_;
  QueryPoolOwner pipelineStatsPool_;
  bool pipelineStatsRecorded_ = false;
  uint32_t queryCapacity_ = 0u;
  uint32_t queryCount_ = 0u;
  std::vector<Bucket> intervalBuckets_;
  std::array<uint64_t, Config::kMaxLags + 1u> kHistogram_{};
  uint64_t statsSamples_ = 0u;

  Buffer* residualOutPtr_ = nullptr;
  std::unique_ptr<Buffer> stateBuf_, stateReadbackBuf_, witnessBuf_, witnessReadbackBuf_, predicateBuf_;
  std::unique_ptr<Buffer> fftBufA_, fftBufB_, fftBufC_, fftCacheA_, accBuf_, corrBuf_, corrWorkBuf_, residualBuf_;
  std::unique_ptr<Buffer> lagEnergyBuf_, normalBuf_, rhsBuf_, cholWorkBuf_, weightsBuf_, energyPartialsBuf_;
  std::unique_ptr<Plan> chunkPlanA_, chunkPlanB_, chunkPlanC_, chunkPlanBC_, corrIfftPlan_;
  std::unique_ptr<Plan> corrIfftPrePlan_, corrIfftDefPlan_;
  std::unique_ptr<Plan> tailPlanA_, tailPlanB_, tailPlanC_, tailPlanBC_;
  std::unique_ptr<Kernel> fftK_, assembleK_, cholK_, applyK_;
};

} // namespace gpu_sparse_eca_cd
