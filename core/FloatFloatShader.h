#pragma once
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
// Shared GLSL 450 float-float (vec2 hi/lo, ~48-bit mantissa) and IEEE-754
// binary64 bit-interchange library. Requires ZERO GL_ARB_gpu_shader_fp64 so one
// unified resident shader pipeline runs across AMD, NVIDIA, Intel, and FP32-only GPUs.
namespace float_float {

// --- Minimal binary64 bit-decode helper for pure FP32 cast/pack shaders ---
inline constexpr char bitsGlsl[] = R"glsl(
float f32_from_f64_bits(uvec2 b) {
  uint sign = b.y & 0x80000000u;
  int exp64 = int((b.y >> 20u) & 0x7ffu);
  uint mh = b.y & 0x000fffffu, ml = b.x;
  if (exp64 == 0x7ff) return uintBitsToFloat(sign | 0x7f800000u | ((mh | ml) != 0u ? 0x00400000u : 0u));
  if (exp64 == 0) return uintBitsToFloat(sign);
  int e = exp64 - 1023;
  if (e > 127) return uintBitsToFloat(sign | 0x7f800000u);
  if (e < -150) return uintBitsToFloat(sign);
  uint top23 = (mh << 3u) | (ml >> 29u);
  uint rem29 = ml & 0x1fffffffu;
  if (e >= -126) {
    bool up = (rem29 > 0x10000000u) || (rem29 == 0x10000000u && (top23 & 1u) != 0u);
    uint packed = ((uint(e + 127) << 23u) | top23) + (up ? 1u : 0u);
    return uintBitsToFloat(sign | packed);
  }
  // Round to subnormal spacing, using the low 29 source bits as sticky.
  uint shift = uint(-126 - e);
  uint sig24 = 0x00800000u | top23;
  uint kept = sig24 >> shift;
  uint discarded = sig24 & ((1u << shift) - 1u);
  uint halfBit = 1u << (shift - 1u);
  bool up = discarded > halfBit ||
            (discarded == halfBit && (rem29 != 0u || (kept & 1u) != 0u));
  return uintBitsToFloat(sign | (kept + (up ? 1u : 0u)));
}
bool f64_bits_finite(uvec2 b) { return ((b.y >> 20u) & 0x7ffu) != 0x7ffu; }
)glsl";

inline constexpr char glsl[] = R"glsl(
// --- Exact error-free transformations (Knuth TwoSum, FMA TwoProd) ---
#if defined(FF_USE_FMA) && defined(FF_FMA_EXACT_OPS)
// Runtime-probed exact inline FMA add/sub/mul: activated ONLY when a GPU passes
// both bit-exact TwoSum/TwoProd cancellation verification AND >= 2x measured speedup
// over NoContraction arithmetic (e.g. SPIRV-Cross/MoltenVK where NoContraction emits
// non-inlined [[clang::optnone]] helper calls). Stays OFF on RADV/ANV/NV where
// NoContraction compiles to single-cycle inline hardware add/sub/mul.
#define FF_FMA_PRECISE
float ff_op_add(float a, float b) { return fma(1.0, a, b); }
float ff_op_sub(float a, float b) { return fma(-1.0, b, a); }
float ff_op_mul(float a, float b) { return fma(a, b, 0.0); }
#else
#define FF_FMA_PRECISE precise
float ff_op_add(float a, float b) { precise float r = a + b; return r; }
float ff_op_sub(float a, float b) { precise float r = a - b; return r; }
float ff_op_mul(float a, float b) { precise float r = a * b; return r; }
#endif
vec2 ff_quick_two_sum(float a, float b) {
  float s = ff_op_add(a, b);
  float d = ff_op_sub(s, a);
  float e = ff_op_sub(b, d);
  return vec2(s, e);
}
vec2 ff_two_sum(float a, float b) {
  float s = ff_op_add(a, b);
  float bb = ff_op_sub(s, a);
  float aa = ff_op_sub(s, bb);
  float da = ff_op_sub(a, aa);
  float db = ff_op_sub(b, bb);
  float e = ff_op_add(da, db);
  return vec2(s, e);
}
#ifdef FF_USE_FMA
// Verified single-rounding hardware FMA TwoProd (enabled only after runtime GPU probe).
vec2 ff_two_prod(float a, float b) {
  float p = ff_op_mul(a, b);
  FF_FMA_PRECISE float e = fma(a, b, -p);
  return vec2(p, e);
}
#else
// Veltkamp-Dekker split and TwoProd use NoContraction fmul/fadd/fsub.
// This fallback avoids the non-fused MAD lowering possible with Fma on GCN4.
// The error-free transform requires representable intermediates, including 4097*a and 4097*b.
vec2 ff_split(float a) {
  float t = ff_op_mul(4097.0, a);
  float d = ff_op_sub(t, a);
  float hi = ff_op_sub(t, d);
  float lo = ff_op_sub(a, hi);
  return vec2(hi, lo);
}
vec2 ff_two_prod(float a, float b) {
  float p = ff_op_mul(a, b);
  vec2 sa = ff_split(a);
  vec2 sb = ff_split(b);
  float p1 = ff_op_mul(sa.x, sb.x);
  float e1 = ff_op_sub(p1, p);
  float p2 = ff_op_mul(sa.x, sb.y);
  float p3 = ff_op_mul(sa.y, sb.x);
  float p4 = ff_op_mul(sa.y, sb.y);
  float e2 = ff_op_add(e1, p2);
  float e3 = ff_op_add(e2, p3);
  float e = ff_op_add(e3, p4);
  return vec2(p, e);
}
#endif
// Same Dekker residual as ff_two_prod(a,a), with one split and one cross
// product. Keep the two ordered additions separate to preserve rounding.
vec2 ff_square_f32(float a) {
#ifdef FF_USE_FMA
  return ff_two_prod(a, a);
#else
  float p = ff_op_mul(a, a);
  vec2 s = ff_split(a);
  float e = ff_op_sub(ff_op_mul(s.x, s.x), p);
  float crossTerm = ff_op_mul(s.x, s.y);
  e = ff_op_add(e, crossTerm);
  e = ff_op_add(e, crossTerm);
  return vec2(p, ff_op_add(e, ff_op_mul(s.y, s.y)));
#endif
}
vec2 ff_from_f32(float a) { return vec2(a, 0.0); }
vec2 ff_from_u32(uint u) {
  uint hi16 = u >> 16u, lo16 = u & 0xffffu;
  return ff_two_sum(float(hi16) * 65536.0, float(lo16));
}
vec2 ff_from_u32_exact24(uint u) {
  return (u <= 16777216u) ? vec2(float(u), 0.0) : ff_from_u32(u);
}
vec2 ff_from_i32(int v) {
  int hi16 = v >> 16, lo16 = v - (hi16 << 16);
  return ff_two_sum(float(hi16) * 65536.0, float(lo16));
}
vec2 ff_neg(vec2 a) { return vec2(-a.x, -a.y); }
vec2 ff_abs(vec2 a) { return a.x < 0.0 ? vec2(-a.x, -a.y) : a; }
bool ff_finite(vec2 a) { return !isnan(a.x) && !isinf(a.x) && !isnan(a.y) && !isinf(a.y); }
// Accurate 20-op double-word addition for normalized inputs (Joldes-Muller-Popescu Alg 6).
vec2 ff_add(vec2 a, vec2 b) {
  vec2 s = ff_two_sum(a.x, b.x);
  vec2 t = ff_two_sum(a.y, b.y);
  float c = ff_op_add(s.y, t.x);
  vec2 v = ff_quick_two_sum(s.x, c);
  float w = ff_op_add(t.y, v.y);
  return ff_quick_two_sum(v.x, w);
}
vec2 ff_sub(vec2 a, vec2 b) { return ff_add(a, vec2(-b.x, -b.y)); }
// Fast 11-op sloppy addition (opt-in for FFT butterflies, power sums, and smooth terms;
// NOT for tight tie-breaks or Gauss-Jordan pivot elimination).
vec2 ff_add_sloppy(vec2 a, vec2 b) {
  vec2 s = ff_two_sum(a.x, b.x);
  float v = ff_op_add(a.y, b.y);
  float w = ff_op_add(s.y, v);
  return ff_quick_two_sum(s.x, w);
}
vec2 ff_sub_sloppy(vec2 a, vec2 b) { return ff_add_sloppy(a, vec2(-b.x, -b.y)); }
vec2 ff_add_f32(vec2 a, float b) {
  vec2 s = ff_two_sum(a.x, b);
  float w = ff_op_add(s.y, a.y);
  return ff_quick_two_sum(s.x, w);
}
#ifdef FF_USE_FMA
vec2 ff_mul(vec2 a, vec2 b) {
  vec2 p = ff_two_prod(a.x, b.x);
  FF_FMA_PRECISE float c = fma(a.x, b.y, p.y);
  FF_FMA_PRECISE float lo = fma(a.y, b.x, c);
  return ff_quick_two_sum(p.x, lo);
}
vec2 ff_mul_f32(vec2 a, float b) {
  vec2 p = ff_two_prod(a.x, b);
  FF_FMA_PRECISE float lo = fma(a.y, b, p.y);
  return ff_quick_two_sum(p.x, lo);
}
vec2 ff_rcp(vec2 b) {
  float th = 1.0 / b.x;
  float ph = ff_op_mul(b.x, th);
  FF_FMA_PRECISE float pl = fma(b.y, th, fma(b.x, th, -ph));
  float dh = ff_op_sub(1.0, ph);
  float d = ff_op_sub(dh, pl);
  float tl = ff_op_mul(d, th);
  return ff_quick_two_sum(th, tl);
}
vec2 ff_div(vec2 a, vec2 b) {
  float th = a.x / b.x;
  float ph = ff_op_mul(b.x, th);
  FF_FMA_PRECISE float pl = fma(b.y, th, fma(b.x, th, -ph));
  float dh = ff_op_sub(a.x, ph);
  float dt = ff_op_sub(dh, pl);
  float d = ff_op_add(dt, a.y);
  return ff_quick_two_sum(th, d / b.x);
}
vec2 ff_div_f32(vec2 a, float b) {
  float th = a.x / b;
  float ph = ff_op_mul(th, b);
  FF_FMA_PRECISE float pl = fma(th, b, -ph);
  float dh = ff_op_sub(a.x, ph);
  float dt = ff_op_sub(dh, pl);
  float d = ff_op_add(dt, a.y);
  return ff_quick_two_sum(th, d / b);
}
vec2 ff_sqrt(vec2 a) {
  if (a.x <= 0.0) return vec2(0.0);
  float x = sqrt(a.x);
  float px = ff_op_mul(x, x);
  FF_FMA_PRECISE float pe = fma(x, x, -px);
  float dh = ff_op_sub(a.x, px);
  float dt = ff_op_sub(dh, pe);
  float rem = ff_op_add(dt, a.y);
  float dx = rem / (2.0 * x);
  return ff_quick_two_sum(x, dx);
}
#else
vec2 ff_mul(vec2 a, vec2 b) {
  vec2 p = ff_two_prod(a.x, b.x);
  float c1 = ff_op_mul(a.x, b.y);
  float c2 = ff_op_mul(a.y, b.x);
  float c = ff_op_add(c1, c2);
  float lo = ff_op_add(p.y, c);
  return ff_quick_two_sum(p.x, lo);
}
vec2 ff_mul_f32(vec2 a, float b) {
  vec2 p = ff_two_prod(a.x, b);
  float c = ff_op_mul(a.y, b);
  float lo = ff_op_add(p.y, c);
  return ff_quick_two_sum(p.x, lo);
}
vec2 ff_rcp(vec2 b) {
  float th = 1.0 / b.x;
  vec2 p = ff_mul_f32(b, th);
  float dh = ff_op_sub(1.0, p.x);
  float d = ff_op_sub(dh, p.y);
  float tl = ff_op_mul(d, th);
  return ff_quick_two_sum(th, tl);
}
vec2 ff_div(vec2 a, vec2 b) {
  float th = a.x / b.x;
  vec2 p = ff_mul_f32(b, th);
  float dh = ff_op_sub(a.x, p.x);
  float dt = ff_op_sub(dh, p.y);
  float d = ff_op_add(dt, a.y);
  return ff_quick_two_sum(th, d / b.x);
}
vec2 ff_div_f32(vec2 a, float b) {
  float th = a.x / b;
  vec2 p = ff_two_prod(th, b);
  float dh = ff_op_sub(a.x, p.x);
  float dt = ff_op_sub(dh, p.y);
  float d = ff_op_add(dt, a.y);
  return ff_quick_two_sum(th, d / b);
}
vec2 ff_sqrt(vec2 a) {
  if (a.x <= 0.0) return vec2(0.0);
  float x = sqrt(a.x);
  vec2 p = ff_square_f32(x);
  float dh = ff_op_sub(a.x, p.x);
  float dt = ff_op_sub(dh, p.y);
  float rem = ff_op_add(dt, a.y);
  float dx = rem / (2.0 * x);
  return ff_quick_two_sum(x, dx);
}
#endif
vec2 ff_mul_u32(vec2 a, uint u) {
  if (u <= 16777216u) return ff_mul_f32(a, float(u));
  return ff_mul(a, ff_from_u32(u));
}
vec2 ff_rsqrt(vec2 a) {
  if (a.x <= 0.0) return vec2(0.0);
  float y = 1.0 / sqrt(a.x);
  vec2 y2 = ff_square_f32(y);
  vec2 ay2 = ff_mul(a, y2);
  float dh = ff_op_sub(1.0, ay2.x);
  float d = ff_op_sub(dh, ay2.y);
  float dy = ff_op_mul(0.5 * y, d);
  return ff_quick_two_sum(y, dy);
}
vec2 ff_norm2_f32(vec2 v) {
  vec2 p1 = ff_square_f32(v.x);
  vec2 p2 = ff_square_f32(v.y);
  vec2 s = ff_two_sum(p1.x, p2.x);
  float lo = ff_op_add(s.y, ff_op_add(p1.y, p2.y));
  return ff_quick_two_sum(s.x, lo);
}
bool ff_lt(vec2 a, vec2 b) { return a.x < b.x || (a.x == b.x && a.y < b.y); }
bool ff_le(vec2 a, vec2 b) { return a.x < b.x || (a.x == b.x && a.y <= b.y); }
bool ff_gt(vec2 a, vec2 b) { return a.x > b.x || (a.x == b.x && a.y > b.y); }
bool ff_ge(vec2 a, vec2 b) { return a.x > b.x || (a.x == b.x && a.y >= b.y); }
vec2 ff_min(vec2 a, vec2 b) { return ff_lt(a, b) ? a : b; }
vec2 ff_max(vec2 a, vec2 b) { return ff_gt(a, b) ? a : b; }
bool ff_eq(vec2 a, vec2 b) { return a.x == b.x && a.y == b.y; }
bool ff_ne(vec2 a, vec2 b) { return !ff_eq(a, b); }
vec2 ff_clamp(vec2 x, vec2 lo, vec2 hi) { return ff_min(ff_max(x, lo), hi); }
vec2 ff_floor(vec2 a) {
  float fx = floor(a.x);
  return fx == a.x ? ff_two_sum(fx, floor(a.y)) : vec2(fx, 0.0);
}
vec2 ff_ceil(vec2 a) {
  float cx = ceil(a.x);
  return cx == a.x ? ff_two_sum(cx, ceil(a.y)) : vec2(cx, 0.0);
}
vec2 ff_trunc(vec2 a) {
  return (a.x < 0.0 || (a.x == 0.0 && a.y < 0.0)) ? ff_ceil(a) : ff_floor(a);
}
vec2 ff_from_u64(uvec2 u) {
  return ff_add(ff_mul_f32(ff_from_u32(u.y), 4294967296.0), ff_from_u32(u.x));
}
vec2 ff_pos_inf() { return vec2(uintBitsToFloat(0x7f800000u), 0.0); }
vec2 ff_nan() { return vec2(uintBitsToFloat(0x7fc00000u), 0.0); }
uvec2 f64_bits_nan() { return uvec2(0u, 0x7ff80000u); }

// --- Complex float-float encoded as vec4(re.x, re.y, im.x, im.y) ---
vec4 cff_zero() { return vec4(0.0); }
vec4 cff_from_vec2(vec2 z) { return vec4(z.x, 0.0, z.y, 0.0); }
vec2 cff_to_vec2(vec4 z) { return vec2(z.x, z.z); }
bool cff_finite(vec4 z) { return ff_finite(z.xy) && ff_finite(z.zw); }
vec4 cff_conj(vec4 z) { return vec4(z.x, z.y, -z.z, -z.w); }
vec4 cff_neg(vec4 z) { return -z; }
// A deferred accumulator's residual may be larger than its leading component.
vec4 cff_renorm(vec4 z) { return vec4(ff_two_sum(z.x, z.y), ff_two_sum(z.z, z.w)); }
vec4 cff_add(vec4 a, vec4 b) { return vec4(ff_add(a.xy, b.xy), ff_add(a.zw, b.zw)); }
vec4 cff_sub(vec4 a, vec4 b) { return vec4(ff_sub(a.xy, b.xy), ff_sub(a.zw, b.zw)); }
vec4 cff_add_sloppy(vec4 a, vec4 b) { return vec4(ff_add_sloppy(a.xy, b.xy), ff_add_sloppy(a.zw, b.zw)); }
vec4 cff_sub_sloppy(vec4 a, vec4 b) { return vec4(ff_sub_sloppy(a.xy, b.xy), ff_sub_sloppy(a.zw, b.zw)); }
#ifdef FF_USE_FMA
vec4 cff_mul(vec4 a, vec4 b) {
  float p1 = ff_op_mul(a.x, b.x);
  FF_FMA_PRECISE float e1 = fma(a.y, b.x, fma(a.x, b.y, fma(a.x, b.x, -p1)));
  float p2 = ff_op_mul(a.z, b.z);
  FF_FMA_PRECISE float e2 = fma(a.w, b.z, fma(a.z, b.w, fma(a.z, b.z, -p2)));
  vec2 sr = ff_two_sum(p1, -p2); vec2 tr = ff_two_sum(e1, -e2);
  float cr = ff_op_add(sr.y, tr.x); vec2 vr = ff_two_sum(sr.x, cr);
  float wr = ff_op_add(tr.y, vr.y); vec2 re = ff_two_sum(vr.x, wr);

  float p3 = ff_op_mul(a.x, b.z);
  FF_FMA_PRECISE float e3 = fma(a.y, b.z, fma(a.x, b.w, fma(a.x, b.z, -p3)));
  float p4 = ff_op_mul(a.z, b.x);
  FF_FMA_PRECISE float e4 = fma(a.w, b.x, fma(a.z, b.y, fma(a.z, b.x, -p4)));
  vec2 si = ff_two_sum(p3, p4); vec2 ti = ff_two_sum(e3, e4);
  float ci = ff_op_add(si.y, ti.x); vec2 vi = ff_two_sum(si.x, ci);
  float wi = ff_op_add(ti.y, vi.y); vec2 im = ff_two_sum(vi.x, wi);
  return vec4(re, im);
}
vec4 cff_mul_sloppy(vec4 a, vec4 b) {
  float p1 = ff_op_mul(a.x, b.x);
  FF_FMA_PRECISE float e1 = fma(a.y, b.x, fma(a.x, b.y, fma(a.x, b.x, -p1)));
  float p2 = ff_op_mul(a.z, b.z);
  FF_FMA_PRECISE float e2 = fma(a.w, b.z, fma(a.z, b.w, fma(a.z, b.z, -p2)));
  vec2 sr = ff_two_sum(p1, -p2);
  float lor = ff_op_sub(ff_op_add(sr.y, e1), e2);
  vec2 re = ff_quick_two_sum(sr.x, lor);

  float p3 = ff_op_mul(a.x, b.z);
  FF_FMA_PRECISE float e3 = fma(a.y, b.z, fma(a.x, b.w, fma(a.x, b.z, -p3)));
  float p4 = ff_op_mul(a.z, b.x);
  FF_FMA_PRECISE float e4 = fma(a.w, b.x, fma(a.z, b.y, fma(a.z, b.x, -p4)));
  vec2 si = ff_two_sum(p3, p4);
  float loi = ff_op_add(ff_op_add(si.y, e3), e4);
  vec2 im = ff_quick_two_sum(si.x, loi);
  return vec4(re, im);
}
vec2 cff_norm2(vec4 z) {
  float p1 = ff_op_mul(z.x, z.x);
  float z2x = z.x + z.x;
  FF_FMA_PRECISE float e1 = fma(z2x, z.y, fma(z.x, z.x, -p1));
  float p2 = ff_op_mul(z.z, z.z);
  float z2z = z.z + z.z;
  FF_FMA_PRECISE float e2 = fma(z2z, z.w, fma(z.z, z.z, -p2));
  vec2 s = ff_two_sum(p1, p2);
  float lo = ff_op_add(s.y, ff_op_add(e1, e2));
  return ff_quick_two_sum(s.x, lo);
}
vec4 cff_madd(vec4 acc, vec4 a, vec4 b) {
  float p1 = ff_op_mul(a.x, b.x);
  FF_FMA_PRECISE float e1 = fma(a.y, b.x, fma(a.x, b.y, fma(a.x, b.x, -p1)));
  float p2 = ff_op_mul(a.z, b.z);
  FF_FMA_PRECISE float e2 = fma(a.w, b.z, fma(a.z, b.w, fma(a.z, b.z, -p2)));
  vec2 sp = ff_two_sum(p1, -p2); vec2 sr = ff_two_sum(acc.x, sp.x);
  float lor = ff_op_add(ff_op_add(acc.y, sr.y), ff_op_add(sp.y, ff_op_sub(e1, e2)));
  vec2 re = ff_two_sum(sr.x, lor);

  float p3 = ff_op_mul(a.x, b.z);
  FF_FMA_PRECISE float e3 = fma(a.y, b.z, fma(a.x, b.w, fma(a.x, b.z, -p3)));
  float p4 = ff_op_mul(a.z, b.x);
  FF_FMA_PRECISE float e4 = fma(a.w, b.x, fma(a.z, b.y, fma(a.z, b.x, -p4)));
  vec2 sq = ff_two_sum(p3, p4); vec2 si = ff_two_sum(acc.z, sq.x);
  float loi = ff_op_add(ff_op_add(acc.w, si.y), ff_op_add(sq.y, ff_op_add(e3, e4)));
  vec2 im = ff_two_sum(si.x, loi);
  return vec4(re, im);
}
vec4 cff_madd_f32_def(vec4 acc, vec4 w, vec2 x) {
  float p1 = ff_op_mul(w.x, x.x);
  FF_FMA_PRECISE float e1 = fma(w.y, x.x, fma(w.x, x.x, -p1));
  float p2 = ff_op_mul(w.z, x.y);
  FF_FMA_PRECISE float e2 = fma(w.w, x.y, fma(w.z, x.y, -p2));
  vec2 sp = ff_two_sum(p1, -p2); vec2 sr = ff_two_sum(acc.x, sp.x);
  float lor = ff_op_add(ff_op_add(acc.y, sr.y), ff_op_add(sp.y, ff_op_sub(e1, e2)));

  float p3 = ff_op_mul(w.x, x.y);
  FF_FMA_PRECISE float e3 = fma(w.y, x.y, fma(w.x, x.y, -p3));
  float p4 = ff_op_mul(w.z, x.x);
  FF_FMA_PRECISE float e4 = fma(w.w, x.x, fma(w.z, x.x, -p4));
  vec2 sq = ff_two_sum(p3, p4); vec2 si = ff_two_sum(acc.z, sq.x);
  float loi = ff_op_add(ff_op_add(acc.w, si.y), ff_op_add(sq.y, ff_op_add(e3, e4)));
  return vec4(sr.x, lor, si.x, loi);
}
vec4 cff_madd_f32(vec4 acc, vec4 w, vec2 x) { return cff_renorm(cff_madd_f32_def(acc, w, x)); }
#else
vec4 cff_mul(vec4 a, vec4 b) {
  vec2 re = ff_sub(ff_mul(a.xy, b.xy), ff_mul(a.zw, b.zw));
  vec2 im = ff_add(ff_mul(a.xy, b.zw), ff_mul(a.zw, b.xy));
  return vec4(re, im);
}
vec4 cff_mul_sloppy(vec4 a, vec4 b) {
  vec2 re = ff_sub_sloppy(ff_mul(a.xy, b.xy), ff_mul(a.zw, b.zw));
  vec2 im = ff_add_sloppy(ff_mul(a.xy, b.zw), ff_mul(a.zw, b.xy));
  return vec4(re, im);
}
vec2 cff_norm2(vec4 z) { return ff_add_sloppy(ff_mul(z.xy, z.xy), ff_mul(z.zw, z.zw)); }
vec4 cff_madd(vec4 acc, vec4 a, vec4 b) { return cff_add(acc, cff_mul(a, b)); }
vec4 cff_madd_f32(vec4 acc, vec4 w, vec2 x) {
  vec2 re = ff_sub(ff_mul_f32(w.xy, x.x), ff_mul_f32(w.zw, x.y));
  vec2 im = ff_add(ff_mul_f32(w.xy, x.y), ff_mul_f32(w.zw, x.x));
  return cff_add(acc, vec4(re, im));
}
vec4 cff_madd_f32_def(vec4 acc, vec4 w, vec2 x) { return cff_madd_f32(acc, w, x); }
#endif
vec4 cff_madd_f32_f32_def(vec4 acc, vec2 w, vec2 x) {
  vec2 p1 = ff_two_prod(w.x, x.x), p2 = ff_two_prod(w.y, x.y);
  vec2 sp = ff_two_sum(p1.x, -p2.x); vec2 sr = ff_two_sum(acc.x, sp.x);
  float lor = ff_op_add(ff_op_add(acc.y, sr.y), ff_op_add(sp.y, ff_op_sub(p1.y, p2.y)));
  vec2 p3 = ff_two_prod(w.x, x.y), p4 = ff_two_prod(w.y, x.x);
  vec2 sq = ff_two_sum(p3.x, p4.x); vec2 si = ff_two_sum(acc.z, sq.x);
  float loi = ff_op_add(ff_op_add(acc.w, si.y), ff_op_add(sq.y, ff_op_add(p3.y, p4.y)));
  return vec4(sr.x, lor, si.x, loi);
}
vec4 cff_madd_f32_f32(vec4 acc, vec2 w, vec2 x) { return cff_renorm(cff_madd_f32_f32_def(acc, w, x)); }
vec4 cff_madd_conj_f32_f32_def(vec4 acc, vec2 y, vec2 x) {
  vec2 p1 = ff_two_prod(y.x, x.x), p2 = ff_two_prod(y.y, x.y);
  vec2 sp = ff_two_sum(p1.x, p2.x); vec2 sr = ff_two_sum(acc.x, sp.x);
  float lor = ff_op_add(ff_op_add(acc.y, sr.y), ff_op_add(sp.y, ff_op_add(p1.y, p2.y)));
  vec2 p3 = ff_two_prod(y.y, x.x), p4 = ff_two_prod(y.x, x.y);
  vec2 sq = ff_two_sum(p3.x, -p4.x); vec2 si = ff_two_sum(acc.z, sq.x);
  float loi = ff_op_add(ff_op_add(acc.w, si.y), ff_op_add(sq.y, ff_op_sub(p3.y, p4.y)));
  return vec4(sr.x, lor, si.x, loi);
}
vec4 cff_madd_conj_f32_f32(vec4 acc, vec2 y, vec2 x) { return cff_renorm(cff_madd_conj_f32_f32_def(acc, y, x)); }
vec4 cff_mul_real(vec4 a, vec2 s) { return vec4(ff_mul(a.xy, s), ff_mul(a.zw, s)); }
vec4 cff_div_real(vec4 a, vec2 s) {
  float ax = abs(s.x);
  if (ax < 1e-36 || ax > 1e36) return vec4(ff_div(a.xy, s), ff_div(a.zw, s));
  vec2 inv = ff_rcp(s);
  return vec4(ff_mul(a.xy, inv), ff_mul(a.zw, inv));
}
vec4 cff_div(vec4 a, vec4 b) {
  vec2 d = cff_norm2(b);
  vec4 num = cff_mul(a, cff_conj(b));
  float ad = abs(d.x);
  if (ad < 1e-36 || ad > 1e36) return vec4(ff_div(num.xy, d), ff_div(num.zw, d));
  vec2 invD = ff_rcp(d);
  return vec4(ff_mul(num.xy, invD), ff_mul(num.zw, invD));
}
vec2 cff_mag(vec4 x) {
  vec2 ax = ff_abs(x.xy), ay = ff_abs(x.zw);
  vec2 hi = ff_max(ax, ay), lo = ff_min(ax, ay);
  if (hi.x == 0.0) return vec2(0.0);
  vec2 r = ff_div(lo, hi);
  return ff_mul(hi, ff_sqrt(ff_add(vec2(1.0, 0.0), ff_mul(r, r))));
}

// --- IEEE-754 binary64 bit interchange (uvec2(lo32, hi32)) with float-float / float32 ---
uvec2 f64_bits_from_f32_bits(uint u) {
  uint sign = u & 0x80000000u;
  uint ex = (u >> 23u) & 0xffu;
  uint mx = u & 0x007fffffu;
  if (ex == 0u) {
    if (mx == 0u) return uvec2(0u, sign);
    int msb = findMSB(mx);
    uint exp64 = uint(874 + msb);
    uint norm = (mx << uint(23 - msb)) & 0x007fffffu;
    return uvec2(norm << 29u, sign | (exp64 << 20u) | (norm >> 3u));
  }
  if (ex == 0xffu) return uvec2(mx << 29u, sign | 0x7ff00000u | (mx >> 3u));
  return uvec2(mx << 29u, sign | ((ex + 896u) << 20u) | (mx >> 3u));
}
uvec2 f64_bits_from_f32(float v) { return f64_bits_from_f32_bits(floatBitsToUint(v)); }

float f32_from_f64_bits(uvec2 b) {
  uint sign = b.y & 0x80000000u;
  int exp64 = int((b.y >> 20u) & 0x7ffu);
  uint mh = b.y & 0x000fffffu, ml = b.x;
  if (exp64 == 0x7ff) return uintBitsToFloat(sign | 0x7f800000u | ((mh | ml) != 0u ? 0x00400000u : 0u));
  if (exp64 == 0) return uintBitsToFloat(sign);
  int e = exp64 - 1023;
  if (e > 127) return uintBitsToFloat(sign | 0x7f800000u);
  if (e < -150) return uintBitsToFloat(sign);
  uint top23 = (mh << 3u) | (ml >> 29u);
  uint rem29 = ml & 0x1fffffffu;
  if (e >= -126) {
    bool up = (rem29 > 0x10000000u) || (rem29 == 0x10000000u && (top23 & 1u) != 0u);
    uint packed = ((uint(e + 127) << 23u) | top23) + (up ? 1u : 0u);
    return uintBitsToFloat(sign | packed);
  }
  // Round to subnormal spacing, using the low 29 source bits as sticky.
  uint shift = uint(-126 - e);
  uint sig24 = 0x00800000u | top23;
  uint kept = sig24 >> shift;
  uint discarded = sig24 & ((1u << shift) - 1u);
  uint halfBit = 1u << (shift - 1u);
  bool up = discarded > halfBit ||
            (discarded == halfBit && (rem29 != 0u || (kept & 1u) != 0u));
  return uintBitsToFloat(sign | (kept + (up ? 1u : 0u)));
}

vec2 ff_from_f64_bits(uvec2 b) {
  uint sign = b.y & 0x80000000u;
  int exp64 = int((b.y >> 20u) & 0x7ffu);
  uint mh = b.y & 0x000fffffu, ml = b.x;
  if (exp64 == 0x7ff) return vec2(uintBitsToFloat(sign | 0x7f800000u | ((mh | ml) != 0u ? 0x00400000u : 0u)), 0.0);
  if (exp64 == 0) return vec2(uintBitsToFloat(sign), 0.0);
  int e = exp64 - 1023;
  if (e > 127) return vec2(uintBitsToFloat(sign | 0x7f800000u), 0.0);
  if (e < -126) return vec2(f32_from_f64_bits(b), 0.0);
  uint top23 = (mh << 3u) | (ml >> 29u);
  float hi = uintBitsToFloat(sign | (uint(e + 127) << 23u) | top23);
  uint rem29 = ml & 0x1fffffffu;
  float loMag = (e < -74) ? ldexp(ldexp(float(rem29), -52), e) : ldexp(float(rem29), e - 52);
  float lo = sign != 0u ? -loMag : loMag;
  return ff_quick_two_sum(hi, lo);
}

uvec2 f64_bits_from_ff(vec2 a) {
  if ((floatBitsToUint(a.x) & 0x7fffffffu) == 0u &&
      (floatBitsToUint(a.y) & 0x7fffffffu) == 0u)
    return f64_bits_from_f32(a.x);
  a = ff_two_sum(a.x, a.y);
  uint ux = floatBitsToUint(a.x);
  uint sign = ux & 0x80000000u;
  uint ex = (ux >> 23u) & 0xffu;
  uint mx = ux & 0x007fffffu;
  if (ex == 0u || ex == 0xffu) return f64_bits_from_f32_bits(ux);
  int e = int(ex) - 127;
  uint hi20 = 0x00100000u | (mx >> 3u);
  uint lo32 = mx << 29u;
  float sy = sign != 0u ? -a.y : a.y;
  float scaled = (e < -75) ? ldexp(ldexp(sy, 64), -12 - e) : ldexp(sy, 52 - e);
  // The binary64 spacing immediately below a power of two is half its spacing above.
  if (mx == 0u && sy < 0.0) {
    uint decrement = uint(roundEven(-2.0 * scaled));
    uint upper = uint(e + 1023) << 20u;
    return uvec2(0u - decrement, sign | (upper - (decrement != 0u ? 1u : 0u)));
  }
  int delta = int(roundEven(scaled));
  if (delta > 0) {
    uint u = uint(delta);
    uint nlo = lo32 + u;
    if (nlo < lo32) hi20 += 1u;
    lo32 = nlo;
    if (hi20 >= 0x00200000u) {
      lo32 = (lo32 >> 1u) | ((hi20 & 1u) << 31u);
      hi20 >>= 1u;
      e += 1;
    }
  } else if (delta < 0) {
    uint u = uint(-delta);
    if (lo32 < u) hi20 -= 1u;
    lo32 -= u;
  }
  return uvec2(lo32, sign | (uint(e + 1023) << 20u) | (hi20 & 0x000fffffu));
}

bool f64_bits_finite(uvec2 b) { return ((b.y >> 20u) & 0x7ffu) != 0x7ffu; }
bool f64_bits_is_zero(uvec2 b) { return ((b.y & 0x7fffffffu) | b.x) == 0u; }
uvec2 f64_ordered_key(uvec2 b) {
  bool neg = (b.y & 0x80000000u) != 0u;
  return uvec2(neg ? ~b.x : b.x, neg ? ~b.y : (b.y ^ 0x80000000u));
}
bool f64_bits_lt(uvec2 a, uvec2 b) {
  uvec2 ka = f64_ordered_key(a), kb = f64_ordered_key(b);
  return ka.y < kb.y || (ka.y == kb.y && ka.x < kb.x);
}
bool f64_bits_gt(uvec2 a, uvec2 b) { return f64_bits_lt(b, a); }
// Exact 53-bit IEEE-754 binary64 llround (ties away from zero, exact on nextafter(+-0.5, 0)).
bool f64_bits_llround(uvec2 b, out int outVal) {
  outVal = 0;
  uint expBits = (b.y >> 20u) & 0x7ffu;
  if (expBits == 0x7ffu) return false;
  bool neg = (b.y & 0x80000000u) != 0u;
  int e = int(expBits) - 1023;
  if (e < -1) { outVal = 0; return true; }
  if (e == -1) { outVal = neg ? -1 : 1; return true; }
  if (e > 30) return false;
  uint mhi = 0x00100000u | (b.y & 0x000fffffu);
  uint ival, halfBit;
  if (e <= 20) {
    ival = mhi >> uint(20 - e);
    halfBit = (e < 20) ? ((mhi >> uint(19 - e)) & 1u) : ((b.x >> 31u) & 1u);
  } else {
    uint sh = uint(e - 20);
    ival = (mhi << sh) | (b.x >> (32u - sh));
    halfBit = (b.x >> (31u - sh)) & 1u;
  }
  ival += halfBit;
  if (ival > 0x7fffffffu) return false;
  outVal = neg ? -int(ival) : int(ival);
  return true;
}

)glsl";

inline std::string glslFor(bool useFma, bool useFmaExactOps = false) {
  if (!useFma) return std::string(glsl);
  std::string prefix = "#define FF_USE_FMA 1\n";
  if (useFmaExactOps) prefix += "#define FF_FMA_EXACT_OPS 1\n";
  return prefix + glsl;
}

// Detect whether a GLSL shader embeds float_float::glsl (and thus honors FF_USE_FMA).
inline bool usesFloatFloat(const char* source) noexcept {
  return source && std::strstr(source, "FF_USE_FMA") != nullptr;
}

// Inject #define FF_USE_FMA 1 (and optionally #define FF_FMA_EXACT_OPS 1 when
// runtime-verified) immediately after the #version directive when useFma is true
// and the shader embeds float_float::glsl. Idempotent; leaves source untouched
// when useFma is false.
inline std::string withFma(std::string source, bool useFma, bool useFmaExactOps = false) {
  if (!useFma || !usesFloatFloat(source.c_str())) return source;
  const bool needFma = source.find("#define FF_USE_FMA") == std::string::npos;
  const bool needExact = useFmaExactOps && source.find("#define FF_FMA_EXACT_OPS") == std::string::npos;
  if (!needFma && !needExact) return source;
  const auto versionPos = source.find("#version");
  const auto lineEnd = versionPos == std::string::npos ? std::string::npos : source.find('\n', versionPos);
  if (lineEnd == std::string::npos)
    throw std::logic_error("Unexpected GLSL header when enabling FF_USE_FMA");
  std::string defines;
  if (needFma) defines += "#define FF_USE_FMA 1\n";
  if (needExact) defines += "#define FF_FMA_EXACT_OPS 1\n";
  source.insert(lineEnd + 1, defines);
  return source;
}

// Strictly fail-safe opt-out for A/B benchmarking or driver regression checks.
// Never bypasses a failing GPU FMA probe to force FMA on.
inline bool fmaDisabledByEnv(const char* disableFmaEnv, const char* legacyFmaEnv) noexcept {
  if (disableFmaEnv && *disableFmaEnv && std::strcmp(disableFmaEnv, "0") != 0) return true;
  if (legacyFmaEnv && std::strcmp(legacyFmaEnv, "0") == 0) return true;
  return false;
}
inline bool fmaDisabledByEnv() noexcept {
  return fmaDisabledByEnv(std::getenv("VECTORWARP_GPU_DISABLE_FMA"),
                          std::getenv("BLAH2_GPU_FF_FMA"));
}

inline bool fmaExactOpsDisabledByEnv(const char* disableExactEnv) noexcept {
  return disableExactEnv && *disableExactEnv && std::strcmp(disableExactEnv, "0") != 0;
}
inline bool fmaExactOpsDisabledByEnv() noexcept {
  return fmaExactOpsDisabledByEnv(std::getenv("VECTORWARP_GPU_DISABLE_FMA_EXACT_OPS"));
}

inline const char* pipelineCacheSuffix(bool fmaDisabled, bool exactOpsDisabled = false) noexcept {
  if (fmaDisabled) return "-dekker";
  return exactOpsDisabled ? "-noexact" : "";
}

// glslang omits OpDecorate NoContraction on OpExtInst GLSL.std.450 Fma even for
// `precise` results. Without it, Mesa NIR (AMD RADV RDNA1-4) can split
// ffma(a, b, -(a * b)) into fmul+fadd and cancel TwoProd's rounding error to 0.
// When the module already uses NoContraction, append OpDecorate NoContraction
// in the Annotations section for every undecorated GLSL.std.450 Fma.
inline std::vector<uint32_t> decorateFmaNoContraction(const uint32_t* words, size_t count) {
  if (!words || count < 5 || words[0] != 0x07230203u) return {};
  uint32_t glslExtId = 0;
  size_t insertPos = 0;
  bool hasAnyNoContraction = false;
  std::vector<uint32_t> decorated;
  std::vector<uint32_t> fmaIds;
  for (size_t i = 5; i < count; ) {
    const uint32_t wc = words[i] >> 16u;
    const uint32_t op = words[i] & 0xffffu;
    if (wc == 0 || i + wc > count) return {};
    if (op == 11u && wc >= 6u) {
      if (std::memcmp(&words[i + 2u], "GLSL.std.450", 13u) == 0) glslExtId = words[i + 1u];
    } else if (op >= 71u && op <= 75u) {
      insertPos = i + wc;
      if (op == 71u && wc == 3u && words[i + 2u] == 42u) {
        hasAnyNoContraction = true;
        decorated.push_back(words[i + 1u]);
      }
    } else if (op == 12u && wc >= 5u && glslExtId != 0u &&
               words[i + 3u] == glslExtId && words[i + 4u] == 50u) {
      fmaIds.push_back(words[i + 2u]);
    }
    i += wc;
  }
  if (!hasAnyNoContraction || insertPos == 0 || fmaIds.empty()) return {};
  std::vector<uint32_t> toAdd;
  toAdd.reserve(fmaIds.size());
  for (uint32_t id : fmaIds) {
    bool found = false;
    for (uint32_t d : decorated) { if (d == id) { found = true; break; } }
    if (!found) { toAdd.push_back(id); decorated.push_back(id); }
  }
  if (toAdd.empty()) return {};
  std::vector<uint32_t> out;
  out.reserve(count + toAdd.size() * 3u);
  out.insert(out.end(), words, words + insertPos);
  for (uint32_t id : toAdd) {
    out.push_back((3u << 16u) | 71u);
    out.push_back(id);
    out.push_back(42u);
  }
  out.insert(out.end(), words + insertPos, words + count);
  return out;
}

// --- High-precision float-float log/log10 (precomputed reciprocal constants) ---
inline constexpr char logGlsl[] = R"glsl(
const vec2 FF_LN2      = vec2(0.693147182464599609375, -1.904654299957768e-09);
const vec2 FF_INV_LN10 = vec2(0.434294492006301879883, -1.010305011872603e-08);
vec2 ff_ln(vec2 a) {
  if (a.x <= 0.0) return vec2(uintBitsToFloat(0x7fc00000u), 0.0);
  int e = 0;
  float mh = frexp(a.x, e);
  float ml = ldexp(a.y, -e);
  vec2 m = ff_quick_two_sum(mh, ml);
  if (m.x < 0.70710678) { m = vec2(m.x * 2.0, m.y * 2.0); e -= 1; }
  // u = (m - 1) / (m + 1), |u| <= 0.1716; ln(m) = 2*u*(1 + u^2/3 + ... + u^18/19)
  vec2 u = ff_div(ff_add_f32(m, -1.0), ff_add_f32(m, 1.0));
  vec2 u2 = ff_mul(u, u);
  // High terms u^8/9 .. u^18/19 contribute <= 1e-7 relative to 1 -> full 48-bit accuracy (<= 7.6e-15) in FP32.
#ifdef FF_USE_FMA
  float tail = fma(u2.x, fma(u2.x, fma(u2.x, fma(u2.x, fma(u2.x, 0.0526315789, 0.0588235294), 0.0666666667), 0.0769230769), 0.0909090909), 0.1111111111);
#else
  float tail = (((((0.0526315789 * u2.x + 0.0588235294) * u2.x + 0.0666666667) * u2.x + 0.0769230769) * u2.x + 0.0909090909) * u2.x + 0.1111111111);
#endif
  vec2 p = ff_add_sloppy(ff_mul_f32(u2, tail), vec2(0.142857149, -6.386212e-09));
  p = ff_add_sloppy(ff_mul(p, u2), vec2(0.200000003, -2.98023228e-09));
  p = ff_add_sloppy(ff_mul(p, u2), vec2(0.333333343, -9.93410776e-09));
  p = ff_add_f32(ff_mul(p, u2), 1.0);
  vec2 lnm = ff_mul(vec2(u.x * 2.0, u.y * 2.0), p);
  return ff_add(lnm, ff_mul_f32(FF_LN2, float(e)));
}
vec2 ff_log10(vec2 a) { return ff_mul(ff_ln(a), FF_INV_LN10); }
)glsl";

// --- High-precision float-float sin/cos and atan2 (precomputed factorial reciprocals) ---
inline constexpr char trigGlsl[] = R"glsl(
const vec2 FF_PI      = vec2(3.1415927410125732421875, -8.742278012618954e-08);
const vec2 FF_TAU     = vec2(6.283185482025146484375,  -1.748455602523791e-07);
const vec2 FF_HALF_PI = vec2(1.5707963705062866210938, -4.371139006309477e-08);
vec4 ff_cos_sin(vec2 x) {
  float kf = roundEven(x.x * 0.63661977236758134);
  int q = int(kf);
  const float P1 = 1.57079637050628662109375;
  const float P2 = -4.3711388286737928865477442741394e-08;
  const float P3 = -1.7763568394002505e-15;
  vec2 r = ff_sub(x, ff_mul_f32(vec2(P1, P2), kf));
  r = ff_sub(r, ff_two_prod(P3, kf));
  vec2 r2 = ff_mul(r, r);
#ifdef FF_USE_FMA
  float cTail = fma(-r2.x, fma(-r2.x, 1.14707456e-11, 2.08767570e-09), 2.75573192e-07);
  float sTail = fma(-r2.x, fma(-r2.x, 7.64716373e-13, 1.60590438e-10), 2.50521084e-08);
#else
  float cTail = (-r2.x * (-r2.x * 1.14707456e-11 + 2.08767570e-09)) + 2.75573192e-07;
  float sTail = (-r2.x * (-r2.x * 7.64716373e-13 + 1.60590438e-10)) + 2.50521084e-08;
#endif
  vec2 c = ff_sub_sloppy(vec2(2.48015876e-05, -3.40699609e-13), ff_mul_f32(r2, cTail));
  c = ff_sub_sloppy(vec2(0.00138888892, -3.36310944e-11), ff_mul(c, r2));
  c = ff_sub_sloppy(vec2(0.0416666679, -1.24176347e-09), ff_mul(c, r2));
  c = ff_add_f32(ff_neg(ff_mul(c, r2)), 0.5);
  c = ff_add_f32(ff_neg(ff_mul(c, r2)), 1.0);
  vec2 s = ff_sub_sloppy(vec2(2.75573188e-06, 3.79357122e-14), ff_mul_f32(r2, sTail));
  s = ff_sub_sloppy(vec2(0.000198412701, -2.72559687e-12), ff_mul(s, r2));
  s = ff_sub_sloppy(vec2(0.00833333377, -4.34617203e-10), ff_mul(s, r2));
  s = ff_sub_sloppy(vec2(0.166666672, -4.96705388e-09), ff_mul(s, r2));
  s = ff_mul(r, ff_add_f32(ff_neg(ff_mul(s, r2)), 1.0));
  int oct = q & 3;
  if (oct == 0) return vec4(c, s);
  if (oct == 1) return vec4(ff_neg(s), c);
  if (oct == 2) return vec4(ff_neg(c), ff_neg(s));
  return vec4(s, ff_neg(c));
}
vec2 ff_atan2(vec2 zy, vec2 zx) {
  vec2 ax = ff_abs(zx), ay = ff_abs(zy);
  if (ax.x + ay.x == 0.0) return vec2(0.0);
  bool swapxy = ff_gt(ay, ax);
  vec2 t = swapxy ? ff_div(ax, ay) : ff_div(ay, ax);
  const vec2 TAN_PI_8 = vec2(0.41421356797218323, -5.599088267806299e-09);
  const vec2 QUARTER_PI = vec2(0.7853981852531433, -2.1855694143368964e-08);
  bool red = ff_gt(t, TAN_PI_8);
  if (red) t = ff_div(ff_sub(t, vec2(1.0, 0.0)), ff_add(t, vec2(1.0, 0.0)));
  vec2 neg_t2 = ff_neg(ff_mul(t, t));
  vec2 v = t, sum = t;
  for (uint j = 1u; j <= 16u; ++j) {
    v = ff_mul(v, neg_t2);
    sum = ff_add(sum, ff_div_f32(v, float(2u * j + 1u)));
  }
  if (red) sum = ff_add(sum, QUARTER_PI);
  if (swapxy) sum = ff_sub(FF_HALF_PI, sum);
  if (zx.x < 0.0) sum = ff_sub(FF_PI, sum);
  return zy.x < 0.0 ? ff_neg(sum) : sum;
}
)glsl";

// Bit-exact host mirror of GLSL f32_from_f64_bits and ff_from_f64_bits.
// Mirrors truncated 24-bit hi, 29-bit remainder float conversion, quick_two_sum,
// signed zero, subnormals, overflow, and Inf/NaN branches bit-for-bit.
inline float uintBitsToFloatHost(uint32_t u) noexcept {
  float f = 0.0f;
  std::memcpy(&f, &u, sizeof(f));
  return f;
}

inline uint32_t floatBitsToUintHost(float f) noexcept {
  uint32_t u = 0u;
  std::memcpy(&u, &f, sizeof(u));
  return u;
}

inline float f32FromF64BitsExact(uint32_t bx, uint32_t by) noexcept {
  const uint32_t sign = by & 0x80000000u;
  const int exp64 = static_cast<int>((by >> 20u) & 0x7ffu);
  const uint32_t mh = by & 0x000fffffu;
  const uint32_t ml = bx;
  if (exp64 == 0x7ff) {
    return uintBitsToFloatHost(sign | 0x7f800000u | ((mh | ml) != 0u ? 0x00400000u : 0u));
  }
  if (exp64 == 0) return uintBitsToFloatHost(sign);
  const int e = exp64 - 1023;
  if (e > 127) return uintBitsToFloatHost(sign | 0x7f800000u);
  if (e < -150) return uintBitsToFloatHost(sign);
  const uint32_t top23 = (mh << 3u) | (ml >> 29u);
  const uint32_t rem29 = ml & 0x1fffffffu;
  if (e >= -126) {
    const bool up = (rem29 > 0x10000000u) || (rem29 == 0x10000000u && (top23 & 1u) != 0u);
    const uint32_t packed = ((static_cast<uint32_t>(e + 127) << 23u) | top23) + (up ? 1u : 0u);
    return uintBitsToFloatHost(sign | packed);
  }
  const uint32_t shift = static_cast<uint32_t>(-126 - e);
  const uint32_t sig24 = 0x00800000u | top23;
  const uint32_t kept = sig24 >> shift;
  const uint32_t discarded = sig24 & ((1u << shift) - 1u);
  const uint32_t halfBit = 1u << (shift - 1u);
  const bool up = discarded > halfBit ||
                  (discarded == halfBit && (rem29 != 0u || (kept & 1u) != 0u));
  return uintBitsToFloatHost(sign | (kept + (up ? 1u : 0u)));
}

inline std::pair<float, float> ffFromF64BitsExact(uint32_t bx, uint32_t by) noexcept {
  const uint32_t sign = by & 0x80000000u;
  const int exp64 = static_cast<int>((by >> 20u) & 0x7ffu);
  const uint32_t mh = by & 0x000fffffu;
  const uint32_t ml = bx;
  if (exp64 == 0x7ff) {
    return {uintBitsToFloatHost(sign | 0x7f800000u | ((mh | ml) != 0u ? 0x00400000u : 0u)), 0.0f};
  }
  if (exp64 == 0) return {uintBitsToFloatHost(sign), 0.0f};
  const int e = exp64 - 1023;
  if (e > 127) return {uintBitsToFloatHost(sign | 0x7f800000u), 0.0f};
  if (e < -126) return {f32FromF64BitsExact(bx, by), 0.0f};
  const uint32_t top23 = (mh << 3u) | (ml >> 29u);
  const float hi = uintBitsToFloatHost(sign | (static_cast<uint32_t>(e + 127) << 23u) | top23);
  const uint32_t rem29 = ml & 0x1fffffffu;
  const float loMag = (e < -74)
      ? std::ldexp(std::ldexp(static_cast<float>(rem29), -52), e)
      : std::ldexp(static_cast<float>(rem29), e - 52);
  const float lo = sign != 0u ? -loMag : loMag;
  const float s = hi + lo;
  const float d = s - hi;
  const float err = lo - d;
  return {s, err};
}

inline std::pair<float, float> fromDouble(double v) noexcept {
  uint64_t u = 0u;
  std::memcpy(&u, &v, sizeof(u));
  return ffFromF64BitsExact(static_cast<uint32_t>(u & 0xffffffffull),
                            static_cast<uint32_t>(u >> 32u));
}

inline std::pair<uint32_t, uint32_t> packDoubleAsFfBits(double v) noexcept {
  const auto [hi, lo] = fromDouble(v);
  return {floatBitsToUintHost(hi), floatBitsToUintHost(lo)};
}

} // namespace float_float
