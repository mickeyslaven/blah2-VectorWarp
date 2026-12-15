// Private GPU-native refinement (unified FP32 + float-float, zero shaderFloat64).
// Included inside VulkanBackend's namespace, after FloatFloatShader/Buffer/NativePlan/Kernel/barrier.
namespace gpu_native {
constexpr uint32_t fft = 1024, maxBins = 2048, tileBlocks = 64, statusWords = 16;
inline constexpr uint32_t selectFft(uint32_t bins) { return bins <= 512u ? 1024u : (bins <= 1024u ? 2048u : 4096u); }
inline constexpr uint32_t selectTileBlocks(uint32_t fftLen) { return fftLen <= 1024u ? 512u : 256u; }
inline constexpr uint64_t workBytes(uint32_t bins) { const uint32_t f = selectFft(bins); return uint64_t(selectTileBlocks(f)) * f * 16; }
inline constexpr uint32_t selectSolveMax(uint32_t bins) {
  const uint32_t rounded = ((bins + 63u) / 64u) * 64u;
  return rounded < 256u ? 256u : (rounded > 2048u ? 2048u : rounded);
}
inline std::string withGeometry(const std::string& body, uint32_t fftLen, uint32_t solveMax, bool useFma = false) {
  const uint32_t r1 = (fftLen == 1024u) ? 32u : 64u;
  const uint32_t r2 = (fftLen == 4096u) ? 64u : 32u;
  const uint32_t logR1 = (r1 == 32u) ? 5u : 6u;
  const uint32_t logR2 = (r2 == 32u) ? 5u : 6u;
  const std::string prefix = std::string("#version 450\n") +
    (useFma ? "#define FF_USE_FMA 1\n" : "") +
    "#define AUTO_R1_VAL " + std::to_string(r1) + "\n"
    "#define AUTO_R2_VAL " + std::to_string(r2) + "\n"
    "const uint CLUTTER_FFT = " + std::to_string(fftLen) + "u;\n"
    "const float CLUTTER_FFT_F = " + std::to_string(fftLen) + ".0;\n"
    "const uint AUTO_R1 = " + std::to_string(r1) + "u;\n"
    "const uint AUTO_R2 = " + std::to_string(r2) + "u;\n"
    "const uint AUTO_LOG_R1 = " + std::to_string(logR1) + "u;\n"
    "const uint AUTO_LOG_R2 = " + std::to_string(logR2) + "u;\n"
    "#define SOLVE_MAX " + std::to_string(solveMax) + "\n";
  const std::string marker = "#version 450\n";
  auto pos = body.find(marker);
  if (pos != 0) throw std::logic_error("Unexpected native refinement shader header");
  return prefix + body.substr(marker.size());
}
enum Status : uint32_t { error, phase, row, channel, referenceBlocks,
  baselineBlocks, residualSamples, mergeSamples, solves, weightFfts,
  inputSamples, activeChannels, factorizations };
struct ForbiddenHostMath {
  static void factorReference() = delete;
  static void solveWeights() = delete;
  static void baseline() = delete;
  static void residual() = delete;
  static void merge() = delete;
};
const std::string common = std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) coherent buffer Status { uint status[]; };
layout(push_constant) uniform Parameters { uint count; uint a; uint b; uint c; int d; } p;
)glsl") + float_float::glsl + R"glsl(
uint index1() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u; }
vec2 mul32(vec2 a, vec2 b) { return vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x); }
bool finite32(vec2 a) { return !any(isnan(a)) && !any(isinf(a)); }
void reject(uint code,uint phase,uint row,uint channel) {
  if(atomicCompSwap(status[0],0u,code)==0u) {
    status[1]=phase; status[2]=row; status[3]=channel;
  }
}
)glsl";

// Overlap-save 2-pass 4-step float-float FFT + float-float spectral accumulator
// Computes exact circular autocorrelation r[k] = sum_n conj(x[n]) * x[(n+k)%N]
// for 0 <= k < B with ~1e-14 relative error and zero shaderFloat64 / FP64 VkFFT.
const std::string autoPack = common + R"glsl(
layout(binding=1) readonly buffer Input { vec2 inputData[]; };
layout(binding=2) writeonly buffer Work { vec4 work[]; };
// a=N, b=autoHop (fft/2), c=valid pairs (<=32), d=first pair block index.
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint pair=i/(2u*CLUTTER_FFT), isB=(i/CLUTTER_FFT)&1u, k=i%CLUTTER_FFT;
  if(pair>=p.c) { work[i]=vec4(0.0); return; }
  uint base=(uint(p.d)+pair)*p.b;
  vec2 value;
  if(isB==0u) value=(k<p.b && base+k<p.a)?inputData[base+k]:vec2(0.0);
  else value=inputData[(base+k)%p.a];
  work[i]=vec4(value.x,0.0,value.y,0.0);
}
)glsl";
const std::string autoPackSingle = common + R"glsl(
layout(binding=1) readonly buffer Input { vec2 inputData[]; };
layout(binding=2) writeonly buffer Work { vec4 work[]; };
// a=N, b=autoHop (fft/2), c=total autoBlocks, d=first block index.
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint blk=i/CLUTTER_FFT, k=i%CLUTTER_FFT;
  uint absBlk=(uint(p.d)+blk)%p.c;
  vec2 value=(k<p.b)?inputData[absBlk*p.b+k]:vec2(0.0);
  work[i]=vec4(value.x,0.0,value.y,0.0);
}
)glsl";
const std::string autoTwiddleInit = common + float_float::trigGlsl + R"glsl(
layout(binding=1) writeonly buffer Twiddle { vec4 twiddle[]; };
void main() {
  uint m=index1(); if(m>=p.count) return;
  twiddle[m]=ff_cos_sin(ff_mul_f32(FF_TAU,float(m)/CLUTTER_FFT_F));
}
)glsl";
const std::string autoFftPass1 = common + R"glsl(
#if defined(FIR_REFERENCE_INPUT)
layout(binding=1) readonly buffer Reference { vec2 reference[]; };
#else
layout(binding=1) readonly buffer Src { vec4 src[]; };
#endif
layout(binding=2) writeonly buffer Dst { vec4 dst[]; };
layout(binding=3) readonly buffer Twiddle { vec4 twiddle[]; };
#if defined(FIR_WEIGHTED_INPUT)
layout(binding=4) readonly buffer Weights { vec4 weights[]; };
#endif
shared vec4 tile[AUTO_R1][17];

vec4 loadPass1(uint batch, uint bin) {
#if defined(FIR_REFERENCE_INPUT)
  // a=batches, b=first reference sample before history, c=history samples.
  uint pos = p.b + batch * (CLUTTER_FFT - p.c) + bin;
  vec2 value = (pos < p.c || pos - p.c >= uint(p.d))
    ? vec2(0.0) : reference[pos - p.c];
  return vec4(value.x, 0.0, value.y, 0.0);
#elif defined(FIR_WEIGHTED_INPUT)
  // a=batches, b=channel, c=reference spectrum offset.
  if (p.b >= status[11]) return vec4(0.0);
  return cff_mul(src[p.c + batch * CLUTTER_FFT + bin],
                 weights[p.b * CLUTTER_FFT + bin]);
#else
  return src[batch * CLUTTER_FFT + bin];
#endif
}
bool forwardPass1() {
#if defined(FIR_REFERENCE_INPUT)
  return true;
#else
  return p.d < 0;
#endif
}
vec4 loadTw(uint m) {
  vec4 w = twiddle[m];
  return forwardPass1() ? cff_conj(w) : w;
}
vec4 mulDi(vec4 z) {
  return forwardPass1() ? vec4(z.z, z.w, -z.x, -z.y) : vec4(-z.z, -z.w, z.x, z.y);
}
void radix4Dif(uint i0, uint i1, uint i2, uint i3, uint col, uint twIdx, uint twStep) {
  vec4 x0 = tile[i0][col], x1 = tile[i1][col], x2 = tile[i2][col], x3 = tile[i3][col];
  vec4 t0 = cff_add_sloppy(x0, x2), t1 = cff_sub_sloppy(x0, x2);
  vec4 t2 = cff_add_sloppy(x1, x3), t3 = cff_sub_sloppy(x1, x3);
  vec4 it3 = mulDi(t3);
  vec4 y0 = cff_add_sloppy(t0, t2);
  vec4 y1 = cff_add_sloppy(t1, it3);
  vec4 y2 = cff_sub_sloppy(t0, t2);
  vec4 y3 = cff_sub_sloppy(t1, it3);
  if (twIdx != 0u) {
    uint m1 = twIdx * twStep;
    y1 = cff_mul_sloppy(y1, loadTw(m1));
    y2 = cff_mul_sloppy(y2, loadTw(m1 << 1u));
    y3 = cff_mul_sloppy(y3, loadTw(m1 * 3u));
  }
  tile[i0][col] = y0;
  tile[i1][col] = y1;
  tile[i2][col] = y2;
  tile[i3][col] = y3;
}
void writePass1(uint bBase, uint k1, uint n2, vec4 v) {
  if (k1 != 0u && n2 != 0u) v = cff_mul_sloppy(v, loadTw(k1 * n2));
  dst[bBase + k1 * AUTO_R2 + n2] = v;
}
// Coalesced radix-4 DIF 4-step pass 1: 16 columns/wg, padded shared tile, 3 barriers.
// count = batches * (AUTO_R2 / 16) * 128, a = batches, d = -1 (forward) or +1 (inverse).
void main() {
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint lid = gl_LocalInvocationID.x;
  uint tilesPerBatch = AUTO_R2 >> 4u;
  uint b = wg / tilesPerBatch, n2Base = (wg % tilesPerBatch) << 4u;
  if (b >= p.a) return;
  uint col = lid & 15u, t = lid >> 4u;
  uint n2 = n2Base + col;
  uint bBase = b * CLUTTER_FFT;
  for (uint r = t; r < AUTO_R1; r += 8u) {
    tile[r][col] = loadPass1(b, r * AUTO_R2 + n2);
  }
  memoryBarrierShared(); barrier();
#if AUTO_R1_VAL == 64
  radix4Dif(t, t + 16u, t + 32u, t + 48u, col, t, CLUTTER_FFT >> 6u);
  uint t2 = t + 8u;
  radix4Dif(t2, t2 + 16u, t2 + 32u, t2 + 48u, col, t2, CLUTTER_FFT >> 6u);
  memoryBarrierShared(); barrier();
  {
    uint blk0 = t >> 2u, j0 = t & 3u, base0 = blk0 << 4u;
    radix4Dif(base0 + j0, base0 + j0 + 4u, base0 + j0 + 8u, base0 + j0 + 12u, col, j0, CLUTTER_FFT >> 4u);
    uint blk1 = t2 >> 2u, j1 = t2 & 3u, base1 = blk1 << 4u;
    radix4Dif(base1 + j1, base1 + j1 + 4u, base1 + j1 + 8u, base1 + j1 + 12u, col, j1, CLUTTER_FFT >> 4u);
  }
  memoryBarrierShared(); barrier();
  for (uint pass = 0u; pass < 2u; ++pass) {
    uint bf = t + (pass << 3u);
    uint base = bf << 2u;
    vec4 x0 = tile[base][col], x1 = tile[base + 1u][col], x2 = tile[base + 2u][col], x3 = tile[base + 3u][col];
    vec4 s0 = cff_add_sloppy(x0, x2), s1 = cff_sub_sloppy(x0, x2);
    vec4 s2 = cff_add_sloppy(x1, x3), s3 = cff_sub_sloppy(x1, x3);
    vec4 is3 = mulDi(s3);
    uint m0 = (bf >> 2u) & 3u, m1 = bf & 3u;
    uint kBase = (m1 << 2u) | m0;
    writePass1(bBase, kBase,       n2, cff_add_sloppy(s0, s2));
    writePass1(bBase, kBase | 16u, n2, cff_add_sloppy(s1, is3));
    writePass1(bBase, kBase | 32u, n2, cff_sub_sloppy(s0, s2));
    writePass1(bBase, kBase | 48u, n2, cff_sub_sloppy(s1, is3));
  }
#else
  radix4Dif(t, t + 8u, t + 16u, t + 24u, col, t, CLUTTER_FFT >> 5u);
  memoryBarrierShared(); barrier();
  {
    uint blk = t >> 1u, j = t & 1u, base = blk << 3u;
    radix4Dif(base + j, base + j + 2u, base + j + 4u, base + j + 6u, col, j, CLUTTER_FFT >> 3u);
  }
  memoryBarrierShared(); barrier();
  for (uint pass = 0u; pass < 2u; ++pass) {
    uint bf = t + (pass << 3u);
    uint base = bf << 1u;
    vec4 x0 = tile[base][col], x1 = tile[base + 1u][col];
    uint m0 = (bf >> 2u) & 3u, m1 = bf & 3u;
    uint kBase = (m1 << 2u) | m0;
    writePass1(bBase, kBase,       n2, cff_add_sloppy(x0, x1));
    writePass1(bBase, kBase | 16u, n2, cff_sub_sloppy(x0, x1));
  }
#endif
}
)glsl";
enum class FirInput { reference, weighted };
inline std::string firPass1(FirInput input) {
  std::string source = autoFftPass1;
  source.insert(source.find('\n') + 1u, input == FirInput::reference
      ? "#define FIR_REFERENCE_INPUT\n" : "#define FIR_WEIGHTED_INPUT\n");
  return source;
}
// p.b shifts only the output, in complex elements. Other callers pass zero.
const std::string autoFftPass2 = common + R"glsl(
layout(binding=1) readonly buffer Src { vec4 src[]; };
layout(binding=2) writeonly buffer Dst { vec4 dst[]; };
layout(binding=3) readonly buffer Twiddle { vec4 twiddle[]; };
shared vec4 tile[AUTO_R2][17];
vec4 loadTw(uint m) {
  vec4 w = twiddle[m];
  return p.d < 0 ? cff_conj(w) : w;
}
vec4 mulDi(vec4 z) {
  return p.d < 0 ? vec4(z.z, z.w, -z.x, -z.y) : vec4(-z.z, -z.w, z.x, z.y);
}
void radix4Dif(uint i0, uint i1, uint i2, uint i3, uint col, uint twIdx, uint twStep) {
  vec4 x0 = tile[i0][col], x1 = tile[i1][col], x2 = tile[i2][col], x3 = tile[i3][col];
  vec4 t0 = cff_add_sloppy(x0, x2), t1 = cff_sub_sloppy(x0, x2);
  vec4 t2 = cff_add_sloppy(x1, x3), t3 = cff_sub_sloppy(x1, x3);
  vec4 it3 = mulDi(t3);
  vec4 y0 = cff_add_sloppy(t0, t2);
  vec4 y1 = cff_add_sloppy(t1, it3);
  vec4 y2 = cff_sub_sloppy(t0, t2);
  vec4 y3 = cff_sub_sloppy(t1, it3);
  if (twIdx != 0u) {
    uint m1 = twIdx * twStep;
    y1 = cff_mul_sloppy(y1, loadTw(m1));
    y2 = cff_mul_sloppy(y2, loadTw(m1 << 1u));
    y3 = cff_mul_sloppy(y3, loadTw(m1 * 3u));
  }
  tile[i0][col] = y0;
  tile[i1][col] = y1;
  tile[i2][col] = y2;
  tile[i3][col] = y3;
}
// Coalesced radix-4 DIF 4-step pass 2: coalesced n2 load, coalesced k1 store, 3 barriers.
// count = batches * (AUTO_R1 / 16) * 128, a = batches, d = -1 (forward) or +1 (inverse).
void main() {
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint lid = gl_LocalInvocationID.x;
  uint tilesPerBatch = AUTO_R1 >> 4u;
  uint b = wg / tilesPerBatch, k1Base = (wg % tilesPerBatch) << 4u;
  if (b >= p.a) return;
  uint bBase = b * CLUTTER_FFT;
  uint n2Lane = lid & 31u, rowGroup = lid >> 5u;
  for (uint rr = rowGroup; rr < 16u; rr += 4u) {
    uint rowBase = bBase + (k1Base + rr) * AUTO_R2;
    for (uint n2 = n2Lane; n2 < AUTO_R2; n2 += 32u) {
      tile[n2][rr] = src[rowBase + n2];
    }
  }
  memoryBarrierShared(); barrier();
  uint col = lid & 15u, t = lid >> 4u;
  uint k1 = k1Base + col;
#if AUTO_R2_VAL == 64
  radix4Dif(t, t + 16u, t + 32u, t + 48u, col, t, CLUTTER_FFT >> 6u);
  uint t2 = t + 8u;
  radix4Dif(t2, t2 + 16u, t2 + 32u, t2 + 48u, col, t2, CLUTTER_FFT >> 6u);
  memoryBarrierShared(); barrier();
  {
    uint blk0 = t >> 2u, j0 = t & 3u, base0 = blk0 << 4u;
    radix4Dif(base0 + j0, base0 + j0 + 4u, base0 + j0 + 8u, base0 + j0 + 12u, col, j0, CLUTTER_FFT >> 4u);
    uint blk1 = t2 >> 2u, j1 = t2 & 3u, base1 = blk1 << 4u;
    radix4Dif(base1 + j1, base1 + j1 + 4u, base1 + j1 + 8u, base1 + j1 + 12u, col, j1, CLUTTER_FFT >> 4u);
  }
  memoryBarrierShared(); barrier();
  for (uint pass = 0u; pass < 2u; ++pass) {
    uint bf = t + (pass << 3u);
    uint base = bf << 2u;
    vec4 x0 = tile[base][col], x1 = tile[base + 1u][col], x2 = tile[base + 2u][col], x3 = tile[base + 3u][col];
    vec4 s0 = cff_add_sloppy(x0, x2), s1 = cff_sub_sloppy(x0, x2);
    vec4 s2 = cff_add_sloppy(x1, x3), s3 = cff_sub_sloppy(x1, x3);
    vec4 is3 = mulDi(s3);
    uint m0 = (bf >> 2u) & 3u, m1 = bf & 3u;
    uint kBase = (m1 << 2u) | m0;
    dst[p.b + bBase + k1 + AUTO_R1 * kBase]         = cff_add_sloppy(s0, s2);
    dst[p.b + bBase + k1 + AUTO_R1 * (kBase | 16u)] = cff_add_sloppy(s1, is3);
    dst[p.b + bBase + k1 + AUTO_R1 * (kBase | 32u)] = cff_sub_sloppy(s0, s2);
    dst[p.b + bBase + k1 + AUTO_R1 * (kBase | 48u)] = cff_sub_sloppy(s1, is3);
  }
#else
  radix4Dif(t, t + 8u, t + 16u, t + 24u, col, t, CLUTTER_FFT >> 5u);
  memoryBarrierShared(); barrier();
  {
    uint blk = t >> 1u, j = t & 1u, base = blk << 3u;
    radix4Dif(base + j, base + j + 2u, base + j + 4u, base + j + 6u, col, j, CLUTTER_FFT >> 3u);
  }
  memoryBarrierShared(); barrier();
  for (uint pass = 0u; pass < 2u; ++pass) {
    uint bf = t + (pass << 3u);
    uint base = bf << 1u;
    vec4 x0 = tile[base][col], x1 = tile[base + 1u][col];
    uint m0 = (bf >> 2u) & 3u, m1 = bf & 3u;
    uint kBase = (m1 << 2u) | m0;
    dst[p.b + bBase + k1 + AUTO_R1 * kBase]         = cff_add_sloppy(x0, x1);
    dst[p.b + bBase + k1 + AUTO_R1 * (kBase | 16u)] = cff_sub_sloppy(x0, x1);
  }
#endif
}
)glsl";
const std::string autoAccumShift = common + R"glsl(
layout(binding=1) readonly buffer Work { vec4 work[]; };
layout(binding=2) buffer AutoSpec { vec4 spec[]; };
// a=valid blocks, count=CLUTTER_FFT. Uses exact shift identity FB_j[k]=FA_j[k]+(-1)^k FA_{j+1}[k].
void main() {
  uint k=index1(); if(k>=p.count) return;
  vec4 acc=spec[k];
  bool odd=(k&1u)!=0u;
  for(uint j=0u;j<p.a;++j) {
    vec4 fa=work[j*CLUTTER_FFT+k], fn=work[(j+1u)*CLUTTER_FFT+k];
    vec4 fb=odd?cff_sub_sloppy(fa,fn):cff_add_sloppy(fa,fn);
    acc=cff_madd(acc,cff_conj(fa),fb);
  }
  spec[k]=acc;
}
)glsl";
const std::string autoAccum = common + R"glsl(
layout(binding=1) readonly buffer Work { vec4 work[]; };
layout(binding=2) buffer AutoSpec { vec4 spec[]; };
// a=valid pairs, count=CLUTTER_FFT.
void main() {
  uint k=index1(); if(k>=p.count) return;
  vec4 acc=spec[k];
  for(uint j=0u;j<p.a;++j) {
    vec4 fa=work[2u*j*CLUTTER_FFT+k], fb=work[(2u*j+1u)*CLUTTER_FFT+k];
    acc=cff_madd(acc,cff_conj(fa),fb);
  }
  spec[k]=acc;
}
)glsl";
const std::string autoCollect = common + R"glsl(
layout(binding=1) readonly buffer Work { vec4 work[]; };
layout(binding=2) writeonly buffer AutoCorr { vec4 autoCorr[]; };
void main() {
  uint k=index1(); if(k>=p.count) return;
  float invL=1.0/CLUTTER_FFT_F;
  vec4 v=work[k];
  vec2 re=v.xy*invL;
  vec2 im=(k==0u)?vec2(0.0):(v.zw*invL);
  autoCorr[k]=vec4(re,im);
}
)glsl";

const std::string referencePack = common + R"glsl(
layout(binding=1) readonly buffer Input { vec2 inputData[]; };
layout(binding=2) writeonly buffer Work { vec2 work[]; };
layout(binding=3) writeonly buffer Suffix { vec2 suffix[]; };
// a=N, b=B, c=hop, d=first block; count=64*CLUTTER_FFT.
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint block=uint(p.d)+i/CLUTTER_FFT, j=i%CLUTTER_FFT;
  int source=int(block*p.c+j)-int(p.b-1u);
  vec2 value=(source<0 || uint(source)>=p.a)?vec2(0):inputData[source];
  if(!finite32(value)) reject(1u,1u,uint(max(source,0)),0u);
  work[i]=value;
  if(j==0u && block*p.c<p.a) atomicAdd(status[4],1u);
  if(p.d==0 && i<p.b-1u) suffix[i]=inputData[p.a-(p.b-1u)+i];
}
)glsl";

// Block overlap-save exact circular cross-correlation using cached reference block FFTs.
// Block 0 uses firstCircSpec (suffix + head of reference) so linear cache_[0] stays untouched.
const std::string firstCircPack = common + R"glsl(
layout(binding=1) readonly buffer Input { vec2 inputData[]; };
layout(binding=2) writeonly buffer Work { vec4 work[]; };
// count=CLUTTER_FFT, a=N, b=B.
void main() {
  uint m=index1(); if(m>=p.count) return;
  vec2 value=vec2(0.0);
  if(m+1u<p.b) {
    value=inputData[p.a-(p.b-1u)+m];
  } else {
    uint idx=m-(p.b-1u);
    if(idx<p.a) value=inputData[idx];
  }
  work[m]=vec4(value.x,0.0,value.y,0.0);
}
)glsl";
const std::string firstCircSave = common + R"glsl(
layout(binding=1) readonly buffer Work { vec4 work[]; };
layout(binding=2) writeonly buffer FirstCirc { vec2 firstCirc[]; };
// count=CLUTTER_FFT.
void main() {
  uint m=index1(); if(m>=p.count) return;
  firstCirc[m]=cff_to_vec2(work[m]);
}
)glsl";
const std::string corrPack = common + R"glsl(
layout(binding=1) readonly buffer Surveillance { vec2 surv[]; };
layout(binding=2) writeonly buffer Work { vec2 work[]; };
// count=tileBlocks*CLUTTER_FFT, a=N, b=B, c=channel, d=firstBlock.
void main() {
  uint i=index1(); if(i>=p.count) return;
  if(p.c>=status[11]) { work[i]=vec2(0.0); return; }
  uint blkOffset=i/CLUTTER_FFT, m=i%CLUTTER_FFT;
  uint blk=uint(p.d)+blkOffset;
  uint hop=CLUTTER_FFT-p.b+1u;
  vec2 val=vec2(0.0);
  if(m>=p.b-1u) {
    uint n=blk*hop+(m-(p.b-1u));
    if(n<p.a) val=surv[p.c*p.a+n];
  }
  work[i]=val;
}
)glsl";
const std::string corrAccum = common + R"glsl(
layout(binding=1) readonly buffer Work { vec2 work[]; };
layout(binding=2) readonly buffer Cache { vec2 cache[]; };
layout(binding=3) readonly buffer FirstCirc { vec2 firstCirc[]; };
layout(binding=4) buffer CorrSpec { vec4 spec[]; };
// count=CLUTTER_FFT, a=valid blocks in tile, b=firstBlock, c=channel.
void main() {
  uint f=index1(); if(f>=p.count || p.c>=status[11]) return;
  uint outIdx=p.c*CLUTTER_FFT+f;
  vec4 acc=spec[outIdx];
  for(uint j=0u;j<p.a;++j) {
    uint blk=p.b+j;
    vec2 y=work[j*CLUTTER_FFT+f];
    vec2 x=(blk==0u)?firstCirc[f]:cache[blk*CLUTTER_FFT+f];
    acc=cff_madd_conj_f32_f32_def(acc,y,x);
  }
  spec[outIdx]=cff_renorm(acc);
}
)glsl";
const std::string corrCollect = common + R"glsl(
layout(binding=1) readonly buffer Work { vec4 work[]; };
layout(binding=2) writeonly buffer Correlations { vec2 corr[]; };
layout(binding=3) writeonly buffer Corr64 { vec4 corr64[]; };
// count=channels*B, a=N, b=B. Writes exact unscaled r_yx[k] = sum_n y[n]*conj(x[(n-k)%N]).
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint ch=i/p.b, k=i%p.b;
  if(ch>=status[11]) { corr[p.b+i]=vec2(0.0); corr64[i]=vec4(0.0); return; }
  float invL=1.0/CLUTTER_FFT_F;
  vec4 v=work[ch*CLUTTER_FFT+k];
  vec4 scaled=vec4(v.xy*invL,v.zw*invL);
  corr64[i]=scaled;
  corr[p.b+i]=vec2(scaled.x+scaled.y,scaled.z+scaled.w);
}
)glsl";

const std::string factor = common + R"glsl(
layout(binding=1) readonly buffer Correlations { vec4 corr[]; };
layout(binding=2) coherent buffer Lower { vec4 lower[]; };
shared uint failed;
shared vec2 diagonal, smallest, largest;
// a=N,b=B. Exactly one workgroup; corr[] is unscaled r[k] in cff.
void main() {
  uint lane=gl_LocalInvocationID.x, B=p.b;
  if(lane==0u) { failed=atomicAdd(status[0],0u); smallest=vec2(3.4e38,0.0); largest=vec2(0.0); }
  barrier(); if(failed!=0u) return;
  vec2 scale=ff_max(ff_sqrt(cff_norm2(corr[0])),vec2(1e-30,0.0));
  for(uint column=0u;column<B;++column) {
    if(lane==0u) {
      vec4 sum=corr[0];
      for(uint k=0u;k<column;++k) {
        vec4 value=lower[column*B+k];
        sum=cff_sub(sum,cff_mul(value,cff_conj(value)));
      }
      if(!cff_finite(sum) || ff_le(sum.xy,ff_mul_f32(scale,1e-12)) || ff_gt(ff_abs(sum.zw),ff_mul_f32(scale,1e-5))) {
        reject(2u,2u,column,0u); failed=1u;
      } else {
        diagonal=ff_sqrt(sum.xy); smallest=ff_min(smallest,diagonal); largest=ff_max(largest,diagonal);
        lower[column*B+column]=vec4(diagonal,0.0,0.0);
      }
    }
    memoryBarrierBuffer(); barrier(); if(failed!=0u) return;
    for(uint row=column+1u+lane;row<B;row+=128u) {
      vec4 sum=corr[row-column];
      for(uint k=0u;k<column;++k) sum=cff_sub(sum,cff_mul(lower[row*B+k],cff_conj(lower[column*B+k])));
      lower[row*B+column]=cff_div_real(sum,diagonal);
    }
    memoryBarrierBuffer(); barrier();
  }
  if(lane==0u) {
    if(ff_lt(smallest,ff_mul_f32(largest,1e-4))) reject(3u,2u,0u,0u);
    else atomicAdd(status[12],1u);
  }
}
)glsl";

const std::string solve = common + R"glsl(
layout(binding=1) readonly buffer Correlations { vec4 corr[]; };
layout(binding=2) readonly buffer Lower { vec4 lower[]; };
layout(binding=3) coherent buffer Solution { vec4 solution[]; };
layout(binding=4) readonly buffer AutoCorr { vec4 autoCorr[]; };
shared uint failed;
shared vec4 localSolution[SOLVE_MAX];
shared vec2 residualPower[128], rhsPower[128];
// a=N,b=B,c=phase (3 initial,4 correction). One workgroup per channel.
void main() {
  uint lane=gl_LocalInvocationID.x,ch=gl_WorkGroupID.x,B=p.b,base=ch*B;
  if(lane==0u) failed=atomicAdd(status[0],0u);
  barrier(); if(failed!=0u || ch>=status[11]) return;
  for(uint row=lane;row<B;row+=128u) localSolution[row]=corr[base+row];
  barrier();
  for(uint k=0u;k<B;++k) {
    if(lane==0u) localSolution[k]=cff_div_real(localSolution[k],lower[k*B+k].xy);
    barrier();
    for(uint row=k+1u+lane;row<B;row+=128u) localSolution[row]=cff_sub(localSolution[row],cff_mul(lower[row*B+k],localSolution[k]));
    barrier();
  }
  for(int row=int(B)-1;row>=0;--row) {
    if(lane==0u) {
      vec4 sum=localSolution[uint(row)];
      for(uint k=uint(row)+1u;k<B;++k) sum=cff_sub(sum,cff_mul(cff_conj(lower[k*B+uint(row)]),localSolution[k]));
      localSolution[uint(row)]=cff_div_real(sum,lower[uint(row)*B+uint(row)].xy);
    }
    barrier();
  }
  vec2 residual=vec2(0.0), rhs=vec2(0.0);
  for(uint row=lane;row<B;row+=128u) {
    if(!cff_finite(localSolution[row])) reject(4u,p.c,row,ch);
    vec4 value=vec4(0.0);
    for(uint col=0u;col<B;++col) {
      vec4 matrix=row>=col?autoCorr[row-col]:cff_conj(autoCorr[col-row]);
      value=cff_add(value,cff_mul(matrix,localSolution[col]));
    }
    vec4 expected=corr[base+row];
    vec4 difference=cff_sub(value,expected);
    residual=ff_add(residual,cff_norm2(difference));
    rhs=ff_add(rhs,cff_norm2(expected));
  }
  residualPower[lane]=residual; rhsPower[lane]=rhs; barrier();
  if(lane==0u) {
    residual=vec2(0.0); rhs=vec2(0.0);
    for(uint i=0u;i<128u;++i) { residual=ff_add(residual,residualPower[i]); rhs=ff_add(rhs,rhsPower[i]); }
    vec2 limit=ff_max(ff_mul_f32(rhs,1e-10),vec2(1e-20,0.0));
    if(!ff_finite(residual) || !ff_finite(rhs) || ff_gt(residual,limit))
      reject(5u,p.c,0u,ch);
    atomicAdd(status[8],1u);
  }
  barrier();
  for(uint row=lane;row<B;row+=128u) solution[base+row]=localSolution[row];
}
)glsl";

// O(B^2) Hermitian Toeplitz Levinson-Durbin in float-float (~48-bit mantissa, full FP32/FMA speed).
// Stores lower[k*B + j] = conj(alpha[k - 1 - j]) so toeplitzSolve reads forward-coalesced with no conj.
const std::string toeplitzFactor = common + R"glsl(
layout(binding=1) readonly buffer Correlations { vec4 corr[]; };
layout(binding=2) coherent buffer Lower { vec4 lower[]; };
shared uint failed;
shared vec4 alpha[SOLVE_MAX], partial[128];
shared vec2 beta, scale;
shared vec4 gamma;
void main() {
  uint lane=gl_LocalInvocationID.x,B=p.b;
  if(lane==0u) {
    failed=atomicAdd(status[0],0u);
    if(failed==0u) {
      scale=corr[0].xy; beta=scale;
      if(!ff_finite(beta) || beta.x<=1e-30) { reject(2u,2u,0u,0u); failed=1u; }
      else {
        lower[0]=vec4(beta,0.0,0.0);
        if(B>1u) {
          vec4 a0=cff_div_real(cff_neg(corr[1]),beta);
          alpha[0]=a0;
          beta=ff_mul(beta,ff_sub(vec2(1.0,0.0),cff_norm2(a0)));
          if(!ff_finite(beta) || ff_le(beta,ff_mul_f32(scale,1e-8))) { reject(3u,2u,1u,0u); failed=1u; }
        }
      }
    }
  }
  memoryBarrierShared(); barrier(); if(failed!=0u)return;
  for(uint k=1u;k<B;++k) {
    for(uint j=lane;j<k;j+=128u) lower[k*B+j]=cff_conj(alpha[k-1u-j]);
    if(lane==0u) lower[k*B+k]=vec4(beta,0.0,0.0);
    if(k+1u<B) {
      vec4 sum=vec4(0.0);
      for(uint j=lane;j<k;j+=128u) sum=cff_madd(sum,corr[k-j],alpha[j]);
      partial[lane]=sum;
      memoryBarrierShared(); barrier();
      if(lane<16u) {
        vec4 s0=cff_add_sloppy(cff_add_sloppy(partial[lane],partial[lane+16u]),cff_add_sloppy(partial[lane+32u],partial[lane+48u]));
        vec4 s1=cff_add_sloppy(cff_add_sloppy(partial[lane+64u],partial[lane+80u]),cff_add_sloppy(partial[lane+96u],partial[lane+112u]));
        partial[lane]=cff_add_sloppy(s0,s1);
      }
      memoryBarrierShared(); barrier();
      if(lane==0u) {
        vec4 t0=cff_add_sloppy(cff_add_sloppy(partial[0],partial[1]),cff_add_sloppy(partial[2],partial[3]));
        vec4 t1=cff_add_sloppy(cff_add_sloppy(partial[4],partial[5]),cff_add_sloppy(partial[6],partial[7]));
        vec4 t2=cff_add_sloppy(cff_add_sloppy(partial[8],partial[9]),cff_add_sloppy(partial[10],partial[11]));
        vec4 t3=cff_add_sloppy(cff_add_sloppy(partial[12],partial[13]),cff_add_sloppy(partial[14],partial[15]));
        vec4 total=cff_add_sloppy(cff_add_sloppy(t0,t1),cff_add_sloppy(t2,t3));
        vec4 q=cff_add(corr[k+1u],total);
        gamma=cff_div_real(cff_neg(q),beta);
        vec2 normG=cff_norm2(gamma);
        if(!cff_finite(gamma) || ff_ge(normG,vec2(1.0,0.0))) { reject(3u,2u,k,0u); failed=1u; }
        else {
          beta=ff_mul(beta,ff_sub(vec2(1.0,0.0),normG));
          if(!ff_finite(beta) || ff_le(beta,ff_mul_f32(scale,1e-8))) { reject(3u,2u,k+1u,0u); failed=1u; }
        }
      }
      memoryBarrierShared(); barrier(); if(failed!=0u)return;
      for(uint j=lane;j<k/2u;j+=128u) {
        uint pair=k-1u-j; vec4 left=alpha[j],right=alpha[pair];
        alpha[j]=cff_madd(left,gamma,cff_conj(right));
        alpha[pair]=cff_madd(right,gamma,cff_conj(left));
      }
      if((k&1u)!=0u && lane==0u) { uint middle=k/2u; vec4 value=alpha[middle];
        alpha[middle]=cff_madd(value,gamma,cff_conj(value)); }
      if(lane==0u) alpha[k]=gamma;
      memoryBarrierShared(); barrier();
    }
  }
  if(lane==0u) atomicAdd(status[12],1u);
}
)glsl";

const std::string toeplitzSolve = common + R"glsl(
layout(binding=1) readonly buffer Correlations { vec4 corr[]; };
layout(binding=2) readonly buffer Lower { vec4 lower[]; };
layout(binding=3) coherent buffer Solution { vec4 solution[]; };
layout(binding=4) readonly buffer AutoCorr { vec4 autoCorr[]; };
shared uint failed;
shared vec4 localSolution[SOLVE_MAX], partial[128];
shared vec2 scale;
shared vec4 mu;
void main() {
  uint lane=gl_LocalInvocationID.x,ch=gl_WorkGroupID.x,B=p.b,base=ch*B;
  if(ch>=status[11])return;
  if(lane==0u) {
    failed=atomicAdd(status[0],0u);
    if(failed==0u) {
      scale=lower[0].xy;
      if(!ff_finite(scale) || scale.x<=1e-30) { reject(2u,p.c,0u,ch); failed=1u; }
      else localSolution[0]=cff_div_real(corr[base],scale);
    }
  }
  memoryBarrierShared(); barrier(); if(failed!=0u)return;
  for(uint k=1u;k<B;++k) {
    vec4 sum=vec4(0.0);
    for(uint j=lane;j<k;j+=128u) sum=cff_madd(sum,autoCorr[k-j],localSolution[j]);
    partial[lane]=sum;
    memoryBarrierShared(); barrier();
    if(lane<16u) {
      vec4 s0=cff_add_sloppy(cff_add_sloppy(partial[lane],partial[lane+16u]),cff_add_sloppy(partial[lane+32u],partial[lane+48u]));
      vec4 s1=cff_add_sloppy(cff_add_sloppy(partial[lane+64u],partial[lane+80u]),cff_add_sloppy(partial[lane+96u],partial[lane+112u]));
      partial[lane]=cff_add_sloppy(s0,s1);
    }
    memoryBarrierShared(); barrier();
    if(lane==0u) {
      vec2 bk=lower[k*B+k].xy;
      if(!ff_finite(bk) || ff_le(bk,ff_mul_f32(scale,1e-8))) { reject(3u,p.c,k,ch); failed=1u; }
      else {
        vec4 t0=cff_add_sloppy(cff_add_sloppy(partial[0],partial[1]),cff_add_sloppy(partial[2],partial[3]));
        vec4 t1=cff_add_sloppy(cff_add_sloppy(partial[4],partial[5]),cff_add_sloppy(partial[6],partial[7]));
        vec4 t2=cff_add_sloppy(cff_add_sloppy(partial[8],partial[9]),cff_add_sloppy(partial[10],partial[11]));
        vec4 t3=cff_add_sloppy(cff_add_sloppy(partial[12],partial[13]),cff_add_sloppy(partial[14],partial[15]));
        vec4 total=cff_add_sloppy(cff_add_sloppy(t0,t1),cff_add_sloppy(t2,t3));
        vec4 rhs=cff_sub(corr[base+k],total);
        mu=cff_div_real(rhs,bk);
        if(!cff_finite(mu)) { reject(4u,p.c,k,ch); failed=1u; }
      }
    }
    memoryBarrierShared(); barrier(); if(failed!=0u)return;
    for(uint j=lane;j<k;j+=128u)
      localSolution[j]=cff_madd(localSolution[j],mu,lower[k*B+j]);
    if(lane==0u) localSolution[k]=mu;
    memoryBarrierShared(); barrier();
  }
  for(uint row=lane;row<B;row+=128u) {
    vec4 sol=localSolution[row];
    if(!cff_finite(sol)) reject(4u,p.c,row,ch);
    solution[base+row]=sol;
  }
}
)glsl";
const std::string toeplitzResidual = common + R"glsl(
layout(binding=1) readonly buffer Correlations { vec2 corr[]; };
layout(binding=2) readonly buffer Solution { vec4 solution[]; };
layout(binding=3) readonly buffer AutoCorr { vec4 autoCorr[]; };
layout(binding=4) writeonly buffer Work { vec4 work[]; };
// count=channels*B, a=N, b=B, c=phase.
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint B=p.b, ch=i/B, row=i-ch*B, base=ch*B;
  if(ch>=status[11] || status[0]!=0u) { work[i]=vec4(0.0); return; }
  vec4 value=vec4(0.0);
  for(uint col=0u;col<B;++col) {
    vec4 matrix=row>=col?autoCorr[row-col]:cff_conj(autoCorr[col-row]);
    value=cff_add(value,cff_mul(matrix,solution[base+col]));
  }
  vec4 expected=cff_from_vec2(corr[B+base+row]);
  vec4 difference=cff_sub(value,expected);
  work[i]=vec4(cff_norm2(difference),cff_norm2(expected));
}
)glsl";
const std::string toeplitzCircPack = common + R"glsl(
layout(binding=1) readonly buffer AutoCorr { vec4 autoCorr[]; };
layout(binding=2) readonly buffer Solution { vec4 solution[]; };
layout(binding=3) writeonly buffer Work { vec4 work[]; };
// count=(1+channels)*CLUTTER_FFT, b=B.
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint batch=i/CLUTTER_FFT, k=i%CLUTTER_FFT, B=p.b;
  if(batch==0u) {
    if(k<B) work[i]=autoCorr[k];
    else if(k>CLUTTER_FFT-B) work[i]=cff_conj(autoCorr[CLUTTER_FFT-k]);
    else work[i]=vec4(0.0);
    return;
  }
  uint ch=batch-1u;
  work[i]=(ch<status[11] && k<B)?solution[ch*B+k]:vec4(0.0);
}
)glsl";
const std::string toeplitzCircMul = common + R"glsl(
layout(binding=1) buffer Work { vec4 work[]; };
// count=channels*CLUTTER_FFT.
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint ch=i/CLUTTER_FFT, k=i%CLUTTER_FFT;
  uint at=(1u+ch)*CLUTTER_FFT+k;
  work[at]=cff_mul(work[k],work[at]);
}
)glsl";
const std::string toeplitzCircRes = common + R"glsl(
layout(binding=1) readonly buffer Correlations { vec4 corr[]; };
layout(binding=2) readonly buffer Work { vec4 work[]; };
layout(binding=3) writeonly buffer OutWork { vec4 outWork[]; };
// count=channels*B, a=N, b=B, c=phase.
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint B=p.b, ch=i/B, row=i-ch*B, base=ch*B;
  if(ch>=status[11] || status[0]!=0u) { outWork[i]=vec4(0.0); return; }
  float invL=1.0/CLUTTER_FFT_F;
  vec4 rawV=work[(1u+ch)*CLUTTER_FFT+row];
  vec4 value=vec4(rawV.xy*invL,rawV.zw*invL);
  vec4 expected=corr[base+row];
  vec4 difference=cff_sub(value,expected);
  outWork[i]=vec4(cff_norm2(difference),cff_norm2(expected));
}
)glsl";
const std::string toeplitzResidualReduce = common + R"glsl(
layout(binding=1) readonly buffer Work { vec4 work[]; };
shared vec2 residualPower[128], rhsPower[128];
// count=128*channels, b=B, c=phase. One workgroup per channel.
void main() {
  uint lane=gl_LocalInvocationID.x, ch=gl_WorkGroupID.x, B=p.b, base=ch*B;
  if(ch>=status[11] || status[0]!=0u) return;
  vec2 residual=vec2(0.0), rhs=vec2(0.0);
  for(uint row=lane;row<B;row+=128u) {
    vec4 w=work[base+row];
    residual=ff_add(residual,w.xy);
    rhs=ff_add(rhs,w.zw);
  }
  residualPower[lane]=residual; rhsPower[lane]=rhs;
  memoryBarrierShared(); barrier();
  if(lane<16u) {
    vec2 r0=ff_add(ff_add(residualPower[lane],residualPower[lane+16u]),ff_add(residualPower[lane+32u],residualPower[lane+48u]));
    vec2 r1=ff_add(ff_add(residualPower[lane+64u],residualPower[lane+80u]),ff_add(residualPower[lane+96u],residualPower[lane+112u]));
    residualPower[lane]=ff_add(r0,r1);
    vec2 b0=ff_add(ff_add(rhsPower[lane],rhsPower[lane+16u]),ff_add(rhsPower[lane+32u],rhsPower[lane+48u]));
    vec2 b1=ff_add(ff_add(rhsPower[lane+64u],rhsPower[lane+80u]),ff_add(rhsPower[lane+96u],rhsPower[lane+112u]));
    rhsPower[lane]=ff_add(b0,b1);
  }
  memoryBarrierShared(); barrier();
  if(lane==0u) {
    vec2 res=ff_add(
      ff_add(ff_add(ff_add(residualPower[0],residualPower[1]),ff_add(residualPower[2],residualPower[3])),
             ff_add(ff_add(residualPower[4],residualPower[5]),ff_add(residualPower[6],residualPower[7]))),
      ff_add(ff_add(ff_add(residualPower[8],residualPower[9]),ff_add(residualPower[10],residualPower[11])),
             ff_add(ff_add(residualPower[12],residualPower[13]),ff_add(residualPower[14],residualPower[15]))));
    vec2 r=ff_add(
      ff_add(ff_add(ff_add(rhsPower[0],rhsPower[1]),ff_add(rhsPower[2],rhsPower[3])),
             ff_add(ff_add(rhsPower[4],rhsPower[5]),ff_add(rhsPower[6],rhsPower[7]))),
      ff_add(ff_add(ff_add(rhsPower[8],rhsPower[9]),ff_add(rhsPower[10],rhsPower[11])),
             ff_add(ff_add(rhsPower[12],rhsPower[13]),ff_add(rhsPower[14],rhsPower[15]))));
    vec2 limit=ff_max(ff_mul_f32(r,1e-10),vec2(1e-20,0.0));
    if(!ff_finite(res) || !ff_finite(r) || ff_gt(res,limit)) reject(5u,p.c,0u,ch);
    atomicAdd(status[8],1u);
  }
}
)glsl";

// Exact 48-bit float-float overlap-save FIR for B > directMaxBins: avoids
// 24-bit FP32 FFT/IFFT ghost-tap impulse-response errors outside the clutter
// window on high-CNR direct-path cancellation.
const std::string weightPack48 = common + R"glsl(
layout(binding=1) readonly buffer Initial { vec4 initial[]; };
layout(binding=2) writeonly buffer Work { vec4 work[]; };
// a=B, count=CLUTTER_FFT*capacity channels.
void main() {
  uint i=index1(); if(i>=p.count) return;
  uint ch=i/CLUTTER_FFT, j=i%CLUTTER_FFT;
  work[i]=(ch<status[11] && j<p.a)?initial[ch*p.a+j]:vec4(0.0);
  if(ch<status[11] && j==0u) atomicAdd(status[9],1u);
}
)glsl";
const std::string residualAndCache48 = common + R"glsl(
layout(binding=1) readonly buffer Work { vec4 work[]; };
layout(binding=2) readonly buffer Initial { vec4 initial[]; };
layout(binding=3) readonly buffer Suffix { vec2 suffix[]; };
layout(binding=4) buffer Surveillance { vec2 surv[]; };
layout(binding=5) writeonly buffer Baseline { vec2 baseline[]; };
layout(binding=6) writeonly buffer BaselineLo { vec2 baselineLo[]; };
// count=samplesValid, a=N, b=B, c=channel, d=start.
void main() {
  uint i=index1(); if(i>=p.count || p.c>=status[11]) return;
  uint hop=CLUTTER_FFT-p.b+1u, j=uint(p.d)+i;
  float invL=1.0/CLUTTER_FFT_F;
  vec4 raw=work[(i/hop)*CLUTTER_FFT+(p.b-1u)+i%hop];
  vec4 lin=cff_renorm(vec4(raw.xy*invL,raw.zw*invL));
  vec4 circ=lin;
  if(j+1u<p.b) {
    for(uint k=j+1u;k<p.b;++k)
      circ=cff_madd_f32_def(circ,initial[p.c*p.b+k],suffix[p.b-1u+j-k]);
    circ=cff_renorm(circ);
  }
  vec2 source=surv[p.c*p.a+j];
  vec2 resRe=ff_add_f32(ff_neg(circ.xy),source.x);
  vec2 resIm=ff_add_f32(ff_neg(circ.zw),source.y);
  vec2 value=vec2(resRe.x,resIm.x);
  if(!finite32(source) || !finite32(value) || !ff_finite(lin.xy) || !ff_finite(lin.zw)) reject(7u,6u,j,p.c);
  baseline[p.c*p.a+j]=vec2(lin.x,lin.z);
  baselineLo[p.c*p.a+j]=vec2(lin.y,lin.w);
  surv[p.c*p.a+j]=value;
  if(i%hop==0u) atomicAdd(status[5],1u);
  if((i&127u)==0u) { uint covered=min(128u,p.count-i);
    atomicAdd(status[6],covered); atomicAdd(status[10],covered); }
}
)glsl";
const std::string castCorrection = common + R"glsl(
layout(binding=1) readonly buffer Solution { vec4 solution[]; };
layout(binding=2) writeonly buffer Rounded { vec2 rounded[]; };
void main() {
  uint i=index1(); if(i>=p.count) return;
  vec2 value=(i/p.a<status[11])?cff_to_vec2(solution[i]):vec2(0);
  if(!finite32(value)) reject(8u,7u,i%p.a,i/p.a);
  rounded[i]=value;
}
)glsl";

const std::string mergeBaselineAndWork48 = common + R"glsl(
layout(binding=1) readonly buffer Work { vec4 work[]; };
layout(binding=2) readonly buffer Baseline { vec2 baseline[]; };
layout(binding=3) readonly buffer BaselineLo { vec2 baselineLo[]; };
layout(binding=4) writeonly buffer Estimate { vec2 estimate[]; };
// count=samplesValid, a=N, b=B, c=channel|(keepSeparate?0x80000000:0), d=start.
void main() {
  uint ch=p.c&0x7fffffffu;
  uint i=index1(); if(i>=p.count || ch>=status[11]) return;
  uint hop=CLUTTER_FFT-p.b+1u, j=uint(p.d)+i;
  float invL=1.0/CLUTTER_FFT_F;
  vec4 raw=work[(i/hop)*CLUTTER_FFT+(p.b-1u)+i%hop];
  vec4 corr=cff_renorm(vec4(raw.xy*invL,raw.zw*invL));
  vec2 corrRe=corr.xy, corrIm=corr.zw;
  vec2 lo=baselineLo[ch*p.a+j];
  vec2 value;
  if((p.c&0x80000000u)!=0u) {
    vec2 rx=ff_add(ff_from_f32(lo.x),corrRe);
    vec2 ry=ff_add(ff_from_f32(lo.y),corrIm);
    value=vec2(rx.x,ry.x);
  } else {
    vec2 hi=baseline[ch*p.a+j];
    vec2 rx=ff_add(ff_add(ff_from_f32(hi.x),ff_from_f32(lo.x)),corrRe);
    vec2 ry=ff_add(ff_add(ff_from_f32(hi.y),ff_from_f32(lo.y)),corrIm);
    value=vec2(rx.x,ry.x);
  }
  if(!ff_finite(corrRe) || !ff_finite(corrIm) || !finite32(value)) reject(9u,8u,j,ch);
  estimate[ch*p.a+j]=value;
  if((i&127u)==0u) atomicAdd(status[7],min(128u,p.count-i));
}
)glsl";
// Exact 48-bit float-float direct FIR for small clutter spans (B <= 64):
// avoids 24-bit FP32 FFT rounding error on high-CNR direct-path cancellation
// and eliminates 4 FFT dispatches per clutter batch.
const std::string residualDirect48 = common + R"glsl(
layout(binding=1) readonly buffer Ref { vec2 ref[]; };
layout(binding=2) readonly buffer Initial { vec4 initial[]; };
layout(binding=3) buffer Surveillance { vec2 surv[]; };
layout(binding=4) writeonly buffer Baseline { vec2 baseline[]; };
layout(binding=5) writeonly buffer BaselineLo { vec2 baselineLo[]; };
shared vec4 sw[64];
shared vec2 sRef[192];
// count=N, a=N, b=B, c=channel, d=blocks.
void main() {
  uint ch=p.c;
  if(ch>=status[11]) return;
  uint lid=gl_LocalInvocationID.x;
  uint wgBase=(gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x)*128u;
  uint pad=p.b-1u;
  uint tileLen=128u+pad;
  if(lid<p.b) sw[lid]=initial[ch*p.b+lid];
  for(uint i=lid;i<tileLen;i+=128u) {
    int srcIdx=int(wgBase)+int(i)-int(pad);
    if(srcIdx<0) srcIdx+=int(p.a);
    sRef[i]=(srcIdx<int(p.a))?ref[uint(srcIdx)]:vec2(0.0);
  }
  memoryBarrierShared(); barrier();
  uint j=wgBase+lid; if(j>=p.a) return;
  vec4 linAcc=vec4(0.0);
  uint linEnd=min(j+1u,p.b);
  uint rAt=lid+pad;
  for(uint k=0u;k<linEnd;++k) linAcc=cff_madd_f32_def(linAcc,sw[k],sRef[rAt-k]);
  vec4 circAcc=linAcc;
  for(uint k=linEnd;k<p.b;++k) circAcc=cff_madd_f32_def(circAcc,sw[k],sRef[rAt-k]);
  linAcc=cff_renorm(linAcc);
  circAcc=cff_renorm(circAcc);
  vec2 linRe=linAcc.xy, linIm=linAcc.zw;
  vec2 source=surv[ch*p.a+j];
  vec2 resRe=ff_add_f32(ff_neg(circAcc.xy),source.x);
  vec2 resIm=ff_add_f32(ff_neg(circAcc.zw),source.y);
  vec2 value=vec2(resRe.x,resIm.x);
  if(!finite32(source) || !finite32(value) || !ff_finite(linRe) || !ff_finite(linIm)) reject(7u,6u,j,ch);
  baseline[ch*p.a+j]=vec2(linRe.x,linIm.x);
  baselineLo[ch*p.a+j]=vec2(linRe.y,linIm.y);
  surv[ch*p.a+j]=value;
  if(j==0u) { atomicAdd(status[5],uint(p.d)); atomicAdd(status[9],1u); }
  if((j&127u)==0u) { uint covered=min(128u,p.a-j);
    atomicAdd(status[6],covered); atomicAdd(status[10],covered); }
}
)glsl";
const std::string mergeDirect48 = common + R"glsl(
layout(binding=1) readonly buffer Ref { vec2 ref[]; };
layout(binding=2) readonly buffer Solution { vec4 solution[]; };
layout(binding=3) readonly buffer Baseline { vec2 baseline[]; };
layout(binding=4) readonly buffer BaselineLo { vec2 baselineLo[]; };
layout(binding=5) writeonly buffer Estimate { vec2 estimate[]; };
shared vec4 sw[64];
shared vec2 sRef[192];
// count=N, a=N, b=B, c=channel|(keepSeparate?0x80000000:0), d=0.
void main() {
  uint ch=p.c&0x7fffffffu;
  if(ch>=status[11]) return;
  uint lid=gl_LocalInvocationID.x;
  uint wgBase=(gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x)*128u;
  uint pad=p.b-1u;
  uint tileLen=128u+pad;
  if(lid<p.b) sw[lid]=solution[ch*p.b+lid];
  for(uint i=lid;i<tileLen;i+=128u) {
    int srcIdx=int(wgBase)+int(i)-int(pad);
    sRef[i]=(srcIdx>=0 && srcIdx<int(p.a))?ref[uint(srcIdx)]:vec2(0.0);
  }
  memoryBarrierShared(); barrier();
  uint j=wgBase+lid; if(j>=p.a) return;
  vec4 corrAcc=vec4(0.0);
  uint linEnd=min(j+1u,p.b);
  uint rAt=lid+pad;
  for(uint k=0u;k<linEnd;++k) corrAcc=cff_madd_f32_def(corrAcc,sw[k],sRef[rAt-k]);
  corrAcc=cff_renorm(corrAcc);
  vec2 corrRe=corrAcc.xy, corrIm=corrAcc.zw;
  vec2 lo=baselineLo[ch*p.a+j];
  vec2 value;
  if((p.c&0x80000000u)!=0u) {
    vec2 rx=ff_add(ff_from_f32(lo.x),corrRe);
    vec2 ry=ff_add(ff_from_f32(lo.y),corrIm);
    value=vec2(rx.x,ry.x);
  } else {
    vec2 hi=baseline[ch*p.a+j];
    vec2 rx=ff_add(ff_add(ff_from_f32(hi.x),ff_from_f32(lo.x)),corrRe);
    vec2 ry=ff_add(ff_add(ff_from_f32(hi.y),ff_from_f32(lo.y)),corrIm);
    value=vec2(rx.x,ry.x);
  }
  if(!ff_finite(corrRe) || !ff_finite(corrIm) || !finite32(value)) reject(9u,8u,j,ch);
  estimate[ch*p.a+j]=value;
  if(j==0u) atomicAdd(status[9],1u);
  if((j&127u)==0u) atomicAdd(status[7],min(128u,p.a-j));
}
)glsl";
class Refinement {
  static constexpr uint32_t directMaxBins = 64u;
  uint32_t samples_, bins_, channels_, fft_, tileBlocks_, solveMax_, hop_, blocks_;
  std::unique_ptr<Buffer> status_, statusReadback_, cache_, work_, autoScratch_, autoTwiddle_, suffix_, firstCircSpec_, lower_, solution_, initial_, weights_, baseline_, baselineLo_, autoCorr64_, autoSpec_, corr64_;
  std::unique_ptr<NativePlan> workPlan_, cachePlan_, tailWorkPlan_;
  std::unique_ptr<Kernel> pack_, packDirect_, factor_, solve_, solveRes_, solveResReduce_, weightsPack_, residualFromWork_, cast_;
  static bool optEnabled(const char* name, bool defaultOn = false) {
    return ::blah2::shippingOptEnabled(name, defaultOn);
  }
  std::unique_ptr<Kernel> autoTwiddleInit_, autoPack_, autoPackSingle_, autoFftPass1_, autoFftPass2_, autoAccum_, autoAccumShift_, autoCollect_;
  std::unique_ptr<Kernel> firReferencePass1_, firWeightedPass1_, firCachePass2_;
  std::unique_ptr<Buffer> firCache_;
  // This spectrum stays live across the residual solve. The FP32 correlation
  // cache has another lifetime and cannot supply the float-float FIR.
  static uint64_t retainedBytes(uint64_t bins, uint64_t elements) {
    return optEnabled("VW_OPT_WH", false) && bins>directMaxBins && elements<=UINT32_MAX
        ? elements*16u : 0u;
  }
  std::unique_ptr<Kernel> firstCircPack_, firstCircSave_, corrPack_, corrAccum_, corrCollect_;
  std::unique_ptr<Kernel> circPack_, circMul_, circRes_, mergeBaselineAndWork_, residualDirect_, mergeDirect_;
  bool toeplitz_ = false, directFir_ = false;
  VkCommandBuffer batchStatusUploadedCmd_ = VK_NULL_HANDLE;
  static void computeToTransferBarrier(VkCommandBuffer command) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }
  static void transferToComputeBarrier(VkCommandBuffer command) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }
  void appendOverlapSave48(VkCommandBuffer command, bool baselinePass, uint32_t flag = 0u, uint32_t sampleLimit = 0u) {
    const bool limited = (sampleLimit >= bins_ && sampleLimit < samples_);
    const uint32_t effSamples = limited ? sampleLimit : samples_;
    const uint32_t effBlocks = (effSamples + hop_ - 1u) / hop_;
    const uint32_t effChannels = limited ? 1u : channels_; // Shadow probe sets activeChannels = 1 (ch 0 only).
    weightsPack_->append(command, {fft_ * effChannels, bins_, 0, 0, 0});
    computeBarrier(command);
    appendAutoFft(command, effChannels, -1);
    computeToTransferBarrier(command);
    VkBufferCopy wCopy{0, 0, uint64_t(effChannels) * fft_ * 16};
    vkCmdCopyBuffer(command, work_->handle, weights_->handle, 1, &wCopy);
    transferToComputeBarrier(command);
    // The reference is identical for every channel. Keep its spectrum in
    // the upper half of work_ while the inverse uses the lower half. The
    // two passes use autoScratch_ in between, so a single channel can
    // overwrite its spectrum and retain the full tile capacity.
    const uint32_t tile = effChannels == 1u ? tileBlocks_ : tileBlocks_ / 2u;
    const uint32_t transientOffset = effChannels == 1u ? 0u : tile * fft_;
    const uint32_t pass1Groups = ((fft_ == 4096u) ? 64u : 32u) / 16u;
    const uint32_t pass2Groups = ((fft_ == 1024u) ? 32u : 64u) / 16u;
    for (uint32_t first = 0; first < effBlocks; first += tile) {
      const uint32_t valid = std::min(tile, effBlocks - first), start = first * hop_;
      const uint32_t samplesValid = std::min(valid * hop_, effSamples - start);
      const uint32_t referenceOffset = firCache_ ? first * fft_ : transientOffset;
      if (baselinePass || !firCache_) {
        firReferencePass1_->append(command, {valid * pass1Groups * 128u, valid, start, bins_ - 1u, int32_t(effSamples)});
        computeBarrier(command);
        auto& forward = firCache_ ? firCachePass2_ : autoFftPass2_;
        forward->append(command, {valid * pass2Groups * 128u, valid, referenceOffset, 0, -1});
        computeBarrier(command);
      }
      for (uint32_t channel = 0; channel < effChannels; ++channel) {
        firWeightedPass1_->append(command, {valid * pass1Groups * 128u, valid, channel, referenceOffset, 1});
        computeBarrier(command);
        autoFftPass2_->append(command, {valid * pass2Groups * 128u, valid, 0, 0, 1});
        computeBarrier(command);
        if (baselinePass)
          residualFromWork_->append(command, {samplesValid, effSamples, bins_, channel, int32_t(start)});
        else
          mergeBaselineAndWork_->append(command, {samplesValid, effSamples, bins_, channel | flag, int32_t(start)});
        computeBarrier(command);
      }
    }
  }
  void appendAutoFft(VkCommandBuffer command, uint32_t batches, int32_t direction) {
    const uint32_t r1 = (fft_ == 1024u) ? 32u : 64u;
    const uint32_t r2 = (fft_ == 4096u) ? 64u : 32u;
    autoFftPass1_->append(command, {batches * (r2 / 16u) * 128u, batches, 0, 0, direction});
    computeBarrier(command);
    autoFftPass2_->append(command, {batches * (r1 / 16u) * 128u, batches, 0, 0, direction});
    computeBarrier(command);
  }
public:
  static uint64_t requiredBytes(uint32_t samples,uint32_t bins,uint32_t channels) {
    if(!bins || bins>maxBins || !samples || bins>samples || !channels || channels>8) return UINT64_MAX;
    const uint32_t f=selectFft(bins), tb=selectTileBlocks(f);
    const uint64_t blocks=(uint64_t(samples)+(f-bins))/(f-bins+1);
    const uint64_t cache=blocks*f;
    if(cache>UINT32_MAX) return UINT64_MAX;
    const uint64_t extraLo=uint64_t(samples)*channels*8;
    return retainedBytes(bins,cache)+std::max(cache*8,uint64_t(samples)*16)+extraLo+16*(2u*uint64_t(tb)*f+uint64_t(bins)*bins+uint64_t(bins)*channels*3+uint64_t(f)*channels+2u*f+bins)+8*(uint64_t(bins)+f)+statusWords*8;
  }
  Refinement(Context& context,uint32_t samples,uint32_t bins,uint32_t channels,
      Buffer& reference,Buffer& correlations,Buffer& originalAndEstimate,
      Buffer& surveillance,Buffer& rounded,bool deviceStatus=false,bool twiddleLut=false,
      bool forceFallbackDirectCache=false,bool forceFallbackTailFft=false)
      :samples_(samples),bins_(bins),channels_(channels),fft_(selectFft(bins)),tileBlocks_(selectTileBlocks(fft_)),solveMax_(selectSolveMax(bins)),
       hop_(fft_-bins+1),blocks_((samples+hop_-1)/hop_),directFir_(bins<=directMaxBins) {
    const char* solver=std::getenv("BLAH2_GPU_TOEPLITZ_SOLVER");
    const bool forceToeplitz=solver && std::string(solver)=="levinson";
    const bool forceDense=solver && std::string(solver)=="dense";
    if(solver && *solver && !forceToeplitz && !forceDense)
      throw std::invalid_argument("BLAH2_GPU_TOEPLITZ_SOLVER must be levinson or dense");
    const auto& limits=context.candidate.properties.limits;
    const uint32_t fftR1=(fft_==1024u)?32u:64u;
    const uint32_t fftShmem=fftR1*17u*16u;
    const uint32_t toeplitzShmem=std::max(solveMax_*16u+4u*1024u, fftShmem), denseShmem=std::max(solveMax_*16u+3u*1024u, fftShmem);
    toeplitz_=forceToeplitz || (!forceDense && limits.maxComputeSharedMemorySize>=toeplitzShmem);
    const uint64_t needed=requiredBytes(samples,bins,channels);
    const uint32_t sharedRequired=toeplitz_?toeplitzShmem:denseShmem;
    if(needed==UINT64_MAX || limits.maxComputeSharedMemorySize<sharedRequired ||
        limits.maxPerStageDescriptorStorageBuffers<7 || limits.maxDescriptorSetStorageBuffers<7)
      throw std::runtime_error("GPU-native refinement capacity is unsupported");
    const bool useFma = ensureVerifiedFma(context);
    auto buffer=[&](uint64_t bytes) {
      if(bytes>limits.maxStorageBufferRange) throw std::runtime_error("GPU-native storage range unavailable");
      return std::make_unique<Buffer>(context,bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    };
    if(deviceStatus&&(correlations.mapped||rounded.mapped))
      throw std::invalid_argument("Deferred clutter solver intermediates must remain unmapped");
    status_=buffer(statusWords*4);
    if(!deviceStatus)
      statusReadback_=std::make_unique<Buffer>(context,statusWords*4,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    cache_=buffer(std::max(uint64_t(blocks_)*fft_*8,uint64_t(samples)*16));
    work_=buffer(uint64_t(tileBlocks_)*fft_*16);
    autoScratch_=buffer(uint64_t(tileBlocks_)*fft_*16);
    autoTwiddle_=buffer(uint64_t(fft_)*16);
    suffix_=buffer(std::max<uint32_t>(1,bins-1)*8);
    firstCircSpec_=buffer(uint64_t(fft_)*8);
    lower_=buffer(uint64_t(bins)*bins*16);
    solution_=buffer(uint64_t(bins)*channels*16);
    initial_=buffer(uint64_t(bins)*channels*16);
    weights_=buffer(uint64_t(fft_)*channels*16);
    autoCorr64_=buffer(uint64_t(bins)*16);
    autoSpec_=buffer(uint64_t(fft_)*16);
    corr64_=buffer(uint64_t(bins)*channels*16);
    workPlan_=std::make_unique<NativePlan>(context,*work_,fft_,tileBlocks_,twiddleLut,false);
#if defined(VKFFT_BACKEND) && !defined(__APPLE__)
    const bool defaultWhTailFft = (context.candidate.properties.vendorID != 0x106Bu);
#else
    const bool defaultWhTailFft = false;
#endif
    if(optEnabled("VW_OPT_WH_TAIL_FFT", defaultWhTailFft)) {
      const uint32_t rem = blocks_ % tileBlocks_;
      if (rem > 0u) {
        try {
          auto plan = std::make_unique<NativePlan>(
              context, *work_, fft_, rem, twiddleLut, false, 0u, 0u, 0u, nullptr, true);
          if (!forceFallbackTailFft && NativePlan::sameSchedule(*plan, *workPlan_)) {
            tailWorkPlan_ = std::move(plan);
            std::cerr << "VW_OPT_WH_TAIL_FFT active=1 fft=" << fft_ << " blocks=" << blocks_
                      << " tile_blocks=" << tileBlocks_ << " tail_blocks=" << rem
                      << " twiddle_lut=" << (twiddleLut ? 1 : 0) << '\n';
          } else {
            std::cerr << "VW_OPT_WH_TAIL_FFT active=0 reason="
                      << (forceFallbackTailFft ? "forced_fallback" : "divergent_vkfft_schedule")
                      << " fft=" << fft_
                      << " blocks=" << blocks_ << " tile_blocks=" << tileBlocks_ << " tail_blocks=" << rem << '\n';
          }
        } catch (const std::exception& e) {
          tailWorkPlan_.reset();
          std::cerr << "VW_OPT_WH_TAIL_FFT active=0 reason=fallback error=" << e.what() << '\n';
        }
      } else {
        std::cerr << "VW_OPT_WH_TAIL_FFT active=0 reason=no_tail fft=" << fft_
                  << " blocks=" << blocks_ << " tile_blocks=" << tileBlocks_ << '\n';
      }
    }
    std::vector<std::unique_ptr<Kernel>*> kernelTargets;
    std::vector<std::string> kernelSources;
    std::vector<KernelSpec> kernelSpecs;
    auto queueKernel=[&](std::unique_ptr<Kernel>& target,const std::string& source,std::vector<Buffer*> buffers) {
      buffers.insert(buffers.begin(),status_.get());
      if(deviceStatus)for(const auto* binding:buffers)binding->requireDeviceLocal("deferred clutter refinement");
      kernelSources.push_back(withGeometry(source,fft_,solveMax_,useFma));
      kernelTargets.push_back(&target);
      kernelSpecs.push_back(KernelSpec{nullptr,std::move(buffers)});
    };
    auto kernel=[&](const std::string& source,std::vector<Buffer*> buffers) {
      buffers.insert(buffers.begin(),status_.get());
      if(deviceStatus)for(const auto* binding:buffers)binding->requireDeviceLocal("deferred clutter refinement");
      const auto specialized=withGeometry(source,fft_,solveMax_,useFma);
      return std::make_unique<Kernel>(context,specialized.c_str(),buffers);
    };
    queueKernel(autoTwiddleInit_,autoTwiddleInit,{autoTwiddle_.get()});
    queueKernel(autoPack_,autoPack,{&reference,work_.get()});
    queueKernel(autoPackSingle_,autoPackSingle,{&reference,work_.get()});
    queueKernel(autoFftPass1_,autoFftPass1,{work_.get(),autoScratch_.get(),autoTwiddle_.get()});
    queueKernel(autoFftPass2_,autoFftPass2,{autoScratch_.get(),work_.get(),autoTwiddle_.get()});
    queueKernel(autoAccum_,autoAccum,{work_.get(),autoSpec_.get()});
    queueKernel(autoAccumShift_,autoAccumShift,{work_.get(),autoSpec_.get()});
    queueKernel(autoCollect_,autoCollect,{work_.get(),autoCorr64_.get()});
    queueKernel(firstCircPack_,firstCircPack,{&reference,work_.get()});
    queueKernel(firstCircSave_,firstCircSave,{work_.get(),firstCircSpec_.get()});
    queueKernel(corrPack_,corrPack,{&surveillance,work_.get()});
    queueKernel(corrAccum_,corrAccum,{work_.get(),cache_.get(),firstCircSpec_.get(),autoScratch_.get()});
    queueKernel(corrCollect_,corrCollect,{work_.get(),&correlations,corr64_.get()});
    queueKernel(pack_,referencePack,{&reference,work_.get(),suffix_.get()});
    if(optEnabled("VW_OPT_WH_DIRECT_CACHE", false)) {
      const uint64_t totalElements = uint64_t(blocks_) * uint64_t(fft_);
      const uint64_t neededCacheBytes = totalElements * 8ull;
      const uint64_t maxSourceIndex = blocks_ > 0u
          ? (uint64_t(blocks_ - 1u) * uint64_t(hop_) + uint64_t(fft_ - 1u))
          : 0ull;
      const bool countsOk = blocks_ > 0u && fft_ > 0u &&
          totalElements <= uint64_t(UINT32_MAX - 127u) &&
          neededCacheBytes <= cache_->bytes &&
          cache_->bytes <= limits.maxStorageBufferRange &&
          maxSourceIndex <= uint64_t(INT32_MAX);
      bool dispatchOk = false;
      if (countsOk) {
        const uint32_t groups = uint32_t((totalElements + 127ull) / 128ull);
        const uint32_t dispX = std::min(groups, 65535u);
        const uint32_t dispY = (groups + dispX - 1u) / dispX;
        dispatchOk = groups > 0u &&
            dispX <= limits.maxComputeWorkGroupCount[0] &&
            dispY <= limits.maxComputeWorkGroupCount[1] &&
            uint64_t(dispX) * uint64_t(dispY) * 128ull <= uint64_t(UINT32_MAX);
      }
      if (countsOk && dispatchOk) {
        try {
          auto plan = std::make_unique<NativePlan>(
              context, *cache_, fft_, blocks_, twiddleLut, false, 0u, 0u, 0u, nullptr, true);
          if (!forceFallbackDirectCache && NativePlan::sameSchedule(*plan, *workPlan_)) {
            packDirect_ = kernel(referencePack, {&reference, cache_.get(), suffix_.get()});
            cachePlan_ = std::move(plan);
            std::cerr << "VW_OPT_WH_DIRECT_CACHE active=1 fft=" << fft_ << " blocks=" << blocks_
                      << " cache_bytes=" << cache_->bytes << " plan_bytes=" << neededCacheBytes
                      << " twiddle_lut=" << (twiddleLut ? 1 : 0) << '\n';
          } else {
            std::cerr << "VW_OPT_WH_DIRECT_CACHE active=0 reason="
                      << (forceFallbackDirectCache ? "forced_fallback" : "divergent_vkfft_schedule")
                      << " fft=" << fft_
                      << " blocks=" << blocks_ << " tile_blocks=" << tileBlocks_ << '\n';
          }
        } catch (const std::exception& e) {
          packDirect_.reset();
          cachePlan_.reset();
          std::cerr << "VW_OPT_WH_DIRECT_CACHE active=0 reason=fallback error=" << e.what() << '\n';
        }
      } else {
        std::cerr << "VW_OPT_WH_DIRECT_CACHE active=0 reason=geometry_or_limits fft=" << fft_
                  << " blocks=" << blocks_ << " cache_bytes=" << cache_->bytes << '\n';
      }
    }
    queueKernel(factor_,toeplitz_?toeplitzFactor:factor,{autoCorr64_.get(),lower_.get()});
    queueKernel(solve_,toeplitz_?toeplitzSolve:solve,{corr64_.get(),lower_.get(),solution_.get(),autoCorr64_.get()});
    if(toeplitz_) {
      queueKernel(circPack_,toeplitzCircPack,{autoCorr64_.get(),solution_.get(),work_.get()});
      queueKernel(circMul_,toeplitzCircMul,{work_.get()});
      queueKernel(circRes_,toeplitzCircRes,{corr64_.get(),work_.get(),autoScratch_.get()});
      queueKernel(solveResReduce_,toeplitzResidualReduce,{autoScratch_.get()});
    }
    baseline_=buffer(uint64_t(samples_)*channels_*8);
    baselineLo_=buffer(uint64_t(samples_)*channels_*8);
    if(directFir_) {
      queueKernel(residualDirect_,residualDirect48,{&reference,initial_.get(),&surveillance,baseline_.get(),baselineLo_.get()});
      queueKernel(mergeDirect_,mergeDirect48,{&reference,solution_.get(),baseline_.get(),baselineLo_.get(),&originalAndEstimate});
    } else {
      queueKernel(firReferencePass1_,firPass1(FirInput::reference),{&reference,autoScratch_.get(),autoTwiddle_.get()});
      const auto bytes=retainedBytes(bins_,uint64_t(blocks_)*fft_);
      if(bytes && bytes<=limits.maxStorageBufferRange) {
        firCache_=buffer(bytes);
        queueKernel(firCachePass2_,autoFftPass2,{autoScratch_.get(),firCache_.get(),autoTwiddle_.get()});
      }
      queueKernel(firWeightedPass1_,firPass1(FirInput::weighted),{firCache_?firCache_.get():work_.get(),autoScratch_.get(),autoTwiddle_.get(),weights_.get()});
      queueKernel(weightsPack_,weightPack48,{initial_.get(),work_.get()});
      queueKernel(residualFromWork_,residualAndCache48,{work_.get(),initial_.get(),suffix_.get(),&surveillance,baseline_.get(),baselineLo_.get()});
      queueKernel(mergeBaselineAndWork_,mergeBaselineAndWork48,{work_.get(),baseline_.get(),baselineLo_.get(),&originalAndEstimate});
    }
    queueKernel(cast_,castCorrection,{solution_.get(),&rounded});
    for(size_t i=0;i<kernelSpecs.size();++i) kernelSpecs[i].source=kernelSources[i].c_str();
    {
      auto built=createKernelsParallel(context,kernelSpecs);
      for(size_t i=0;i<built.size();++i) *kernelTargets[i]=std::move(built[i]);
    }
    {
      VkCommandBuffer initCmd=VK_NULL_HANDLE;
      VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      alloc.commandPool=context.pool;alloc.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;alloc.commandBufferCount=1;
      check(vkAllocateCommandBuffers(context.device,&alloc,&initCmd),"auto twiddle command allocation");
      try{
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(initCmd,&bi),"auto twiddle recording");
        autoTwiddleInit_->append(initCmd,{fft_,0,0,0,0});
        barrier(initCmd);
        check(vkEndCommandBuffer(initCmd),"auto twiddle recording");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};si.commandBufferCount=1;si.pCommandBuffers=&initCmd;
        ensureContextNotTimedOut(context,"auto twiddle submit");
        check(vkQueueSubmit(context.queue,1,&si,context.fence),"auto twiddle submit");
        checkFenceWait(context, context.fence, waitFenceBounded(context, context.fence, "auto twiddle wait"),"auto twiddle wait");
        check(vkResetFences(context.device,1,&context.fence),"auto twiddle fence reset");
      }catch(...){context.quarantine.retireCommandBuffer(context.device,context.pool,initCmd);throw;}
      context.quarantine.retireCommandBuffer(context.device,context.pool,initCmd);
    }
    std::cerr<<"GPU native storage requested_bytes="<<needed<<" fft="<<fft_<<" tile_blocks="<<tileBlocks_<<" retained_fir="<<(firCache_?firCache_->bytes:0)
      <<" shader_float64=0 arithmetic=fp32_ff verified_fma="<<(useFma?1:0)
      <<" host_dsp_workspace_bytes=0 cpu_baseline_calls=0 cpu_solve_calls=0\n";
  }
  Buffer& borrowedReference() { return *cache_; }
  Buffer& borrowedWork() { return *work_; }
  Buffer& baselineBuffer() { return *baseline_; }
  Buffer& statusBuffer() { return *status_; }
  Buffer* statusReadbackBuffer() { return statusReadback_.get(); }
  Buffer& suffixBuffer() { return *suffix_; }
  bool directCacheEnabled() const { return bool(cachePlan_ && packDirect_); }
  uint32_t tailWorkBatches() const { return tailWorkPlan_ ? (blocks_ % tileBlocks_) : 0u; }
  void resetStatus(uint32_t active) {
    if(!statusReadback_||!statusReadback_->mapped)throw std::logic_error("Host reset of device-only native status");
    std::array<uint32_t,statusWords> values{};
    values[activeChannels]=active;
    std::memcpy(statusReadback_->mapped,values.data(),sizeof(values));
    statusReadback_->flush(0,statusReadback_->bytes);
  }
  std::array<uint32_t,statusWords> readStatus() {
    if(!statusReadback_||!statusReadback_->mapped)throw std::logic_error("Host read of device-only native status");
    statusReadback_->invalidate(0,statusReadback_->bytes);
    std::array<uint32_t,statusWords> values{};
    std::memcpy(values.data(),statusReadback_->mapped,sizeof(values));
    if(values[error]) {
      std::ostringstream why;
      why<<"GPU native precision guard code="<<values[error]
        <<" device_phase="<<values[phase]<<" row="<<values[row]<<" channel="<<values[channel];
      throw ClutterRejected(why.str());
    }
    return values;
  }
  uint32_t blocks() const { return blocks_; }
  uint32_t fft() const { return fft_; }
  uint32_t hop() const { return hop_; }
  void clearBatchStatusUploadedCmd(VkCommandBuffer command) noexcept {
    if (batchStatusUploadedCmd_ == command) batchStatusUploadedCmd_ = VK_NULL_HANDLE;
  }
  uint32_t shadowProbeSamples() const {
    const uint32_t autoHop = fft_ / 2u;
    const uint32_t oneStepAuto = (tileBlocks_ > 1u ? (tileBlocks_ - 1u) : 1u) * autoHop;
    const uint32_t oneTileFir = tileBlocks_ * hop_;
    const uint32_t cap = std::min(oneStepAuto, oneTileFir);
    const uint32_t aligned = (cap / autoHop) * autoHop;
    if (aligned >= samples_ || aligned < std::max<uint32_t>(fft_, bins_ * 16u))
      return samples_;
    return aligned;
  }
  // Optional sampleLimit in [bins_, samples_) restricts work to a prefix slice
  // for single-channel (activeChannels == 1, ch 0) shadow-probe solves.
  void appendAutoCorrelation(VkCommandBuffer command, uint32_t sampleLimit = 0u) {
    const uint32_t effSamples = (sampleLimit >= bins_ && sampleLimit < samples_) ? sampleLimit : samples_;
    const uint32_t autoHop = fft_ / 2u;
    const uint32_t autoBlocks = (effSamples + autoHop - 1u) / autoHop;
    vkCmdFillBuffer(command, autoSpec_->handle, 0, autoSpec_->bytes, 0);
    if(statusReadback_) vkCmdFillBuffer(command, status_->handle, 0, status_->bytes, 0);
    barrier(command);
    if((effSamples % autoHop) == 0u && autoBlocks >= 1u) {
      const uint32_t stepBatch = tileBlocks_ - 1u;
      for(uint32_t first=0; first<autoBlocks; first+=stepBatch) {
        const uint32_t valid = std::min(stepBatch, autoBlocks - first);
        const uint32_t batches = valid + 1u;
        autoPackSingle_->append(command, {batches*fft_, effSamples, autoHop, autoBlocks, int32_t(first)});
        computeBarrier(command);
        appendAutoFft(command, batches, -1);
        autoAccumShift_->append(command, {fft_, valid, 0, 0, 0});
        computeBarrier(command);
      }
    } else {
      const uint32_t pairBatch = tileBlocks_ / 2u;
      for(uint32_t first=0; first<autoBlocks; first+=pairBatch) {
        const uint32_t valid = std::min(pairBatch, autoBlocks - first);
        const uint32_t batches = 2u * valid;
        autoPack_->append(command, {batches*fft_, effSamples, autoHop, valid, int32_t(first)});
        computeBarrier(command);
        appendAutoFft(command, batches, -1);
        autoAccum_->append(command, {fft_, valid, 0, 0, 0});
        computeBarrier(command);
      }
    }
    computeToTransferBarrier(command);
    VkBufferCopy copy{0, 0, uint64_t(fft_) * 16};
    vkCmdCopyBuffer(command, autoSpec_->handle, work_->handle, 1, &copy);
    transferToComputeBarrier(command);
    appendAutoFft(command, 1, 1);
    autoCollect_->append(command, {bins_, 0, 0, 0, 0});
    computeBarrier(command);
  }
  void appendReference(VkCommandBuffer command, uint32_t sampleLimit = 0u) {
    const bool limited = (sampleLimit >= bins_ && sampleLimit < samples_);
    const uint32_t effSamples = limited ? sampleLimit : samples_;
    const uint32_t effBlocks = (effSamples + hop_ - 1u) / hop_;
    if(!limited && cachePlan_ && packDirect_) {
      packDirect_->append(command,{blocks_*fft_,samples_,bins_,hop_,0});
      computeBarrier(command);
      cachePlan_->append(command,-1);
      computeBarrier(command);
      return;
    }
    for(uint32_t first=0;first<effBlocks;first+=tileBlocks_) {
      const uint32_t valid=std::min(tileBlocks_,effBlocks-first);
      const bool useTail=(!limited) && (valid<tileBlocks_) && bool(tailWorkPlan_);
      const uint32_t packBlocks=useTail?valid:tileBlocks_;
      pack_->append(command,{packBlocks*fft_,effSamples,bins_,hop_,int32_t(first)});
      computeBarrier(command);
      (useTail?*tailWorkPlan_:*workPlan_).append(command,-1);
      computeToTransferBarrier(command);
      VkBufferCopy copy{0,uint64_t(first)*fft_*8,uint64_t(valid)*fft_*8};
      vkCmdCopyBuffer(command,work_->handle,cache_->handle,1,&copy);
      transferToComputeBarrier(command);
    }
  }
  void appendReferenceCirc(VkCommandBuffer command, uint32_t sampleLimit = 0u) {
    const uint32_t effSamples = (sampleLimit >= bins_ && sampleLimit < samples_) ? sampleLimit : samples_;
    firstCircPack_->append(command,{fft_,effSamples,bins_,0,0});
    computeBarrier(command);
    appendAutoFft(command, 1, -1);
    firstCircSave_->append(command,{fft_,0,0,0,0});
    computeBarrier(command);
  }
  void appendCrossCorrelations(VkCommandBuffer command, uint32_t sampleLimit = 0u) {
    const bool limited = (sampleLimit >= bins_ && sampleLimit < samples_);
    const uint32_t effSamples = limited ? sampleLimit : samples_;
    const uint32_t effBlocks = (effSamples + hop_ - 1u) / hop_;
    const uint32_t effChannels = limited ? 1u : channels_;
    computeToTransferBarrier(command);
    if(statusReadback_ && batchStatusUploadedCmd_!=command) {
      batchStatusUploadedCmd_=command;
      VkBufferCopy statusCopy{0, 0, status_->bytes};
      vkCmdCopyBuffer(command, statusReadback_->handle, status_->handle, 1, &statusCopy);
    }
    vkCmdFillBuffer(command, autoScratch_->handle, 0, uint64_t(effChannels) * fft_ * 16, 0);
    transferToComputeBarrier(command);
    for(uint32_t first=0; first<effBlocks; first+=tileBlocks_) {
      const uint32_t valid=std::min(tileBlocks_, effBlocks-first);
      const bool useTail=(!limited) && (valid<tileBlocks_) && bool(tailWorkPlan_);
      const uint32_t packBlocks=useTail?valid:tileBlocks_;
      for(uint32_t ch=0; ch<effChannels; ++ch) {
        corrPack_->append(command, {packBlocks*fft_, effSamples, bins_, ch, int32_t(first)});
        computeBarrier(command);
        (useTail?*tailWorkPlan_:*workPlan_).append(command, -1);
        computeBarrier(command);
        corrAccum_->append(command, {fft_, valid, first, ch, 0});
        computeBarrier(command);
      }
    }
    computeToTransferBarrier(command);
    VkBufferCopy copy{0, 0, uint64_t(effChannels) * fft_ * 16};
    vkCmdCopyBuffer(command, autoScratch_->handle, work_->handle, 1, &copy);
    transferToComputeBarrier(command);
    appendAutoFft(command, effChannels, 1);
    corrCollect_->append(command, {bins_*effChannels, effSamples, bins_, 0, 0});
    computeBarrier(command);
  }
  void appendFactor(VkCommandBuffer command, uint32_t sampleLimit = 0u) {
    const uint32_t effSamples = (sampleLimit >= bins_ && sampleLimit < samples_) ? sampleLimit : samples_;
    factor_->append(command,{128,effSamples,bins_,0,0});
    computeBarrier(command);
    if(statusReadback_) {
      computeToTransferBarrier(command);
      VkBufferCopy copy{0,0,status_->bytes};
      vkCmdCopyBuffer(command,status_->handle,statusReadback_->handle,1,&copy);
    }
  }
  void appendSolve(VkCommandBuffer command,bool initial, uint32_t sampleLimit = 0u) {
    const bool limited = (sampleLimit >= bins_ && sampleLimit < samples_);
    const uint32_t effSamples = limited ? sampleLimit : samples_;
    const uint32_t effChannels = limited ? 1u : channels_;
    const uint32_t phase=initial?3u:4u;
    solve_->append(command,{128*effChannels,effSamples,bins_,phase,0});
    computeBarrier(command);
    if(toeplitz_) {
      const uint32_t batches=1u+effChannels;
      circPack_->append(command,{batches*fft_,effSamples,bins_,phase,0});
      computeBarrier(command);
      appendAutoFft(command, batches, -1);
      circMul_->append(command,{effChannels*fft_,0,0,0,0});
      computeBarrier(command);
      appendAutoFft(command, batches, 1);
      circRes_->append(command,{bins_*effChannels,effSamples,bins_,phase,0});
      computeBarrier(command);
      solveResReduce_->append(command,{128*effChannels,effSamples,bins_,phase,0});
      computeBarrier(command);
    }
    if(initial) {
      barrier(command);
      VkBufferCopy copy{0,0,initial_->bytes};
      vkCmdCopyBuffer(command,solution_->handle,initial_->handle,1,&copy);
      barrier(command);
    } else {
      cast_->append(command,{bins_*effChannels,bins_,0,0,0});
      computeBarrier(command);
    }
  }
  void appendBaseline(VkCommandBuffer command, uint32_t sampleLimit = 0u) {
    const bool limited = (sampleLimit >= bins_ && sampleLimit < samples_);
    const uint32_t effSamples = limited ? sampleLimit : samples_;
    const uint32_t effBlocks = (effSamples + hop_ - 1u) / hop_;
    const uint32_t effChannels = limited ? 1u : channels_;
    if(directFir_) {
      for(uint32_t channel=0;channel<effChannels;++channel)
        residualDirect_->append(command,{effSamples,effSamples,bins_,channel,int32_t(effBlocks)});
      computeBarrier(command);
      return;
    }
    appendOverlapSave48(command, true, 0u, sampleLimit);
  }
  void appendResidual(VkCommandBuffer command) {
    computeBarrier(command);
  }
  void appendCorrectionAndMerge(VkCommandBuffer command,bool keepSeparate=false) {
    const uint32_t flag=keepSeparate?0x80000000u:0u;
    if(directFir_) {
      for(uint32_t channel=0;channel<channels_;++channel)
        mergeDirect_->append(command,{samples_,samples_,bins_,channel|flag,0});
      computeBarrier(command);
    } else {
      computeToTransferBarrier(command);
      VkBufferCopy copy{0,0,initial_->bytes};
      vkCmdCopyBuffer(command,solution_->handle,initial_->handle,1,&copy);
      transferToComputeBarrier(command);
      appendOverlapSave48(command, false, flag);
    }
    if(statusReadback_) {
      computeToTransferBarrier(command);
      VkBufferCopy copy{0,0,status_->bytes};
      vkCmdCopyBuffer(command,status_->handle,statusReadback_->handle,1,&copy);
      if(batchStatusUploadedCmd_==command) batchStatusUploadedCmd_=VK_NULL_HANDLE;
    }
  }
};

// Timestamp query pairs delimit actual device commands, never host fence latency.
class Timestamps {
  Context& context_;
  VkQueryPool pool_=VK_NULL_HANDLE;
  std::array<double,12> observed_{};
  uint32_t observedMask_=0;
public:
  explicit Timestamps(Context& context):context_(context) {
    if (!context.timestampValidBits) return;
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryType=VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount=24;
    check(vkCreateQueryPool(context.device,&info,nullptr,&pool_),"GPU-native timestamp pool");
  }
  double observed(uint32_t stage)const{if(stage>=12||!(observedMask_&(1u<<stage)))throw std::logic_error("GPU timestamp was not observed");
  return observed_[stage];}
  uint32_t observedMask()const{return observedMask_;}
  ~Timestamps(){ context_.quarantine.retireQueryPool(context_.device,pool_); }
  void begin(VkCommandBuffer command,uint32_t stage) {
    if (!pool_) return;
    vkCmdResetQueryPool(command,pool_,2*stage,2);
    vkCmdWriteTimestamp(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,pool_,2*stage);
  }
  void end(VkCommandBuffer command,uint32_t stage) {
    if (!pool_) return;
    vkCmdWriteTimestamp(command,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,pool_,2*stage+1);
  }
  double millisecondsNonBlocking(uint32_t stage) const {
    if (!pool_ || stage >= observed_.size()) return -1.0;
    uint64_t ticks[2]{};
    const VkResult r = vkGetQueryPoolResults(context_.device, pool_, 2 * stage, 2,
      sizeof(ticks), ticks, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (r != VK_SUCCESS) return -1.0;
    const uint64_t mask = context_.timestampValidBits == 64 ? UINT64_MAX : ((uint64_t(1) << context_.timestampValidBits) - 1);
    return double((ticks[1] - ticks[0]) & mask) * double(context_.candidate.properties.limits.timestampPeriod) / 1e6;
  }
  double milliseconds(uint32_t stage) {
    if (!pool_) {
      if(stage>=observed_.size())throw std::logic_error("GPU timestamp evidence index overflow");
      observed_[stage]=0.0; observedMask_|=1u<<stage; return 0.0;
    }
    gpu_host::Scope hostQuery(context_.hostTiming,"query.read",stage);
    uint64_t ticks[2]{};
    context_.requireReadable();
    check(vkGetQueryPoolResults(context_.device,pool_,2*stage,2,sizeof(ticks),ticks,sizeof(uint64_t),
      VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT),"GPU-native timestamp read");
    const uint64_t mask=context_.timestampValidBits==64?UINT64_MAX:((uint64_t(1)<<context_.timestampValidBits)-1);
    if(stage>=observed_.size())throw std::logic_error("GPU timestamp evidence index overflow");
    const double value=double((ticks[1]-ticks[0])&mask)*double(context_.candidate.properties.limits.timestampPeriod)/1e6;
    observed_[stage]=value;
    observedMask_|=1u<<stage;
    return value;
  }
};
} // namespace gpu_native
