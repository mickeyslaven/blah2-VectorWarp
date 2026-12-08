#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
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
  if (e < -149) return uintBitsToFloat(sign);
  uint top23 = (mh << 3u) | (ml >> 29u);
  if (e >= -126) {
    uint rem29 = ml & 0x1fffffffu;
    bool up = (rem29 > 0x10000000u) || (rem29 == 0x10000000u && (top23 & 1u) != 0u);
    uint packed = ((uint(e + 127) << 23u) | top23) + (up ? 1u : 0u);
    return uintBitsToFloat(sign | packed);
  }
  float mag = ldexp(1.0 + float(top23) * exp2(-23.0), e);
  return sign != 0u ? -mag : mag;
}
bool f64_bits_finite(uvec2 b) { return ((b.y >> 20u) & 0x7ffu) != 0x7ffu; }
)glsl";

inline constexpr char glsl[] = R"glsl(
// --- Exact error-free transformations (Knuth TwoSum, FMA TwoProd) ---
vec2 ff_quick_two_sum(float a, float b) {
  precise float s = a + b;
  precise float d = s - a;
  precise float e = b - d;
  return vec2(s, e);
}
vec2 ff_two_sum(float a, float b) {
  precise float s = a + b;
  precise float bb = s - a;
  precise float aa = s - bb;
  precise float da = a - aa;
  precise float db = b - bb;
  precise float e = da + db;
  return vec2(s, e);
}
#ifdef FF_USE_FMA
// Verified single-rounding hardware FMA TwoProd (enabled only after runtime GPU probe).
vec2 ff_two_prod(float a, float b) {
  precise float p = a * b;
  precise float e = fma(a, b, -p);
  return vec2(p, e);
}
#else
// Exact Veltkamp-Dekker split & TwoProd: uses ONLY NoContraction fmul/fadd/fsub
// (never Fma, which glslang does not mark NoContraction and GCN4 can lower to non-fused MAD).
vec2 ff_split(float a) {
  precise float t = 4097.0 * a;
  precise float d = t - a;
  precise float hi = t - d;
  precise float lo = a - hi;
  return vec2(hi, lo);
}
vec2 ff_two_prod(float a, float b) {
  precise float p = a * b;
  vec2 sa = ff_split(a);
  vec2 sb = ff_split(b);
  precise float p1 = sa.x * sb.x;
  precise float e1 = p1 - p;
  precise float p2 = sa.x * sb.y;
  precise float p3 = sa.y * sb.x;
  precise float p4 = sa.y * sb.y;
  precise float e2 = e1 + p2;
  precise float e3 = e2 + p3;
  precise float e = e3 + p4;
  return vec2(p, e);
}
#endif
vec2 ff_from_f32(float a) { return vec2(a, 0.0); }
vec2 ff_from_u32(uint u) {
  uint hi16 = u >> 16u, lo16 = u & 0xffffu;
  return ff_two_sum(float(hi16) * 65536.0, float(lo16));
}
vec2 ff_from_i32(int v) {
  int hi16 = v >> 16, lo16 = v - (hi16 << 16);
  return ff_two_sum(float(hi16) * 65536.0, float(lo16));
}
vec2 ff_neg(vec2 a) { return vec2(-a.x, -a.y); }
vec2 ff_abs(vec2 a) { return a.x < 0.0 ? vec2(-a.x, -a.y) : a; }
bool ff_finite(vec2 a) { return !isnan(a.x) && !isinf(a.x) && !isnan(a.y) && !isinf(a.y); }
vec2 ff_add(vec2 a, vec2 b) {
  vec2 s = ff_two_sum(a.x, b.x);
  vec2 t = ff_two_sum(a.y, b.y);
  s = ff_two_sum(s.x, s.y + t.x);
  return ff_two_sum(s.x, s.y + t.y);
}
vec2 ff_sub(vec2 a, vec2 b) { return ff_add(a, vec2(-b.x, -b.y)); }
vec2 ff_add_f32(vec2 a, float b) {
  vec2 s = ff_two_sum(a.x, b);
  s.y += a.y;
  return ff_quick_two_sum(s.x, s.y);
}
vec2 ff_mul(vec2 a, vec2 b) {
  vec2 p = ff_two_prod(a.x, b.x);
  precise float c1 = a.x * b.y;
  precise float c2 = a.y * b.x;
  precise float c = c1 + c2;
  precise float lo = p.y + c;
  return ff_two_sum(p.x, lo);
}
vec2 ff_mul_f32(vec2 a, float b) {
  vec2 p = ff_two_prod(a.x, b);
  precise float c = a.y * b;
  precise float lo = p.y + c;
  return ff_two_sum(p.x, lo);
}
vec2 ff_div(vec2 a, vec2 b) {
  float q1 = a.x / b.x;
  vec2 r = ff_sub(a, ff_mul_f32(b, q1));
  float q2 = r.x / b.x;
  r = ff_sub(r, ff_mul_f32(b, q2));
  float q3 = r.x / b.x;
  return ff_add_f32(ff_quick_two_sum(q1, q2), q3);
}
vec2 ff_div_f32(vec2 a, float b) {
  float q1 = a.x / b;
  vec2 p = ff_two_prod(q1, b);
  vec2 r = ff_sub(a, p);
  float q2 = r.x / b;
  return ff_quick_two_sum(q1, q2);
}
vec2 ff_sqrt(vec2 a) {
  if (a.x <= 0.0) return vec2(0.0);
  float x = sqrt(a.x);
  vec2 rem = ff_sub(a, ff_two_prod(x, x));
  float dx = rem.x / (2.0 * x);
  return ff_quick_two_sum(x, dx);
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
  float tx = trunc(a.x);
  return tx == a.x ? ff_two_sum(tx, trunc(a.y)) : vec2(tx, 0.0);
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
vec4 cff_add(vec4 a, vec4 b) { return vec4(ff_add(a.xy, b.xy), ff_add(a.zw, b.zw)); }
vec4 cff_sub(vec4 a, vec4 b) { return vec4(ff_sub(a.xy, b.xy), ff_sub(a.zw, b.zw)); }
vec4 cff_mul(vec4 a, vec4 b) {
  vec2 re = ff_sub(ff_mul(a.xy, b.xy), ff_mul(a.zw, b.zw));
  vec2 im = ff_add(ff_mul(a.xy, b.zw), ff_mul(a.zw, b.xy));
  return vec4(re, im);
}
vec4 cff_mul_real(vec4 a, vec2 s) { return vec4(ff_mul(a.xy, s), ff_mul(a.zw, s)); }
vec4 cff_div_real(vec4 a, vec2 s) { return vec4(ff_div(a.xy, s), ff_div(a.zw, s)); }
vec2 cff_norm2(vec4 z) { return ff_add(ff_mul(z.xy, z.xy), ff_mul(z.zw, z.zw)); }
vec4 cff_div(vec4 a, vec4 b) {
  vec2 d = cff_norm2(b);
  return vec4(ff_div(ff_add(ff_mul(a.xy, b.xy), ff_mul(a.zw, b.zw)), d),
              ff_div(ff_sub(ff_mul(a.zw, b.xy), ff_mul(a.xy, b.zw)), d));
}
vec2 cff_mag(vec4 x) {
  vec2 ax = ff_abs(x.xy), ay = ff_abs(x.zw);
  vec2 hi = ff_max(ax, ay), lo = ff_min(ax, ay);
  if (hi.x == 0.0) return vec2(0.0);
  vec2 r = ff_div(lo, hi);
  return ff_mul(hi, ff_sqrt(ff_add(vec2(1.0, 0.0), ff_mul(r, r))));
}

// --- Exact IEEE-754 binary64 (uvec2(lo32, hi32)) <-> float-float / float32 ---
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
  if (e < -149) return uintBitsToFloat(sign);
  uint top23 = (mh << 3u) | (ml >> 29u);
  if (e >= -126) {
    uint rem29 = ml & 0x1fffffffu;
    bool up = (rem29 > 0x10000000u) || (rem29 == 0x10000000u && (top23 & 1u) != 0u);
    uint packed = ((uint(e + 127) << 23u) | top23) + (up ? 1u : 0u);
    return uintBitsToFloat(sign | packed);
  }
  float mag = ldexp(1.0 + float(top23) * exp2(-23.0), e);
  return sign != 0u ? -mag : mag;
}

vec2 ff_from_f64_bits(uvec2 b) {
  uint sign = b.y & 0x80000000u;
  int exp64 = int((b.y >> 20u) & 0x7ffu);
  uint mh = b.y & 0x000fffffu, ml = b.x;
  if (exp64 == 0x7ff) return vec2(uintBitsToFloat(sign | 0x7f800000u | ((mh | ml) != 0u ? 0x00400000u : 0u)), 0.0);
  if (exp64 == 0) return vec2(uintBitsToFloat(sign), 0.0);
  int e = exp64 - 1023;
  if (e > 127) return vec2(uintBitsToFloat(sign | 0x7f800000u), 0.0);
  if (e < -149) return vec2(uintBitsToFloat(sign), 0.0);
  uint top23 = (mh << 3u) | (ml >> 29u);
  if (e < -126) {
    float mag = ldexp(1.0 + float(top23) * exp2(-23.0), e);
    return vec2(sign != 0u ? -mag : mag, 0.0);
  }
  float hi = uintBitsToFloat(sign | (uint(e + 127) << 23u) | top23);
  uint rem29 = ml & 0x1fffffffu;
  float loMag = (e < -74) ? ldexp(ldexp(float(rem29), -52), e) : ldexp(float(rem29), e - 52);
  float lo = sign != 0u ? -loMag : loMag;
  return ff_quick_two_sum(hi, lo);
}

uvec2 f64_bits_from_ff(vec2 a) {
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
    if (hi20 < 0x00100000u) {
      hi20 = (hi20 << 1u) | (lo32 >> 31u);
      lo32 <<= 1u;
      e -= 1;
    }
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

inline std::string glslFor(bool useFma) {
  return useFma ? (std::string("#define FF_USE_FMA 1\n") + glsl) : std::string(glsl);
}

// Detect whether a GLSL shader embeds float_float::glsl (and thus honors FF_USE_FMA).
inline bool usesFloatFloat(const char* source) noexcept {
  return source && std::strstr(source, "FF_USE_FMA") != nullptr;
}

// Inject #define FF_USE_FMA 1 immediately after the #version directive when
// useFma is true and the shader embeds float_float::glsl. Idempotent if
// already defined; leaves source untouched when useFma is false.
inline std::string withFma(std::string source, bool useFma) {
  if (!useFma || !usesFloatFloat(source.c_str())) return source;
  if (source.find("#define FF_USE_FMA") != std::string::npos) return source;
  const auto versionPos = source.find("#version");
  const auto lineEnd = versionPos == std::string::npos ? std::string::npos : source.find('\n', versionPos);
  if (lineEnd == std::string::npos)
    throw std::logic_error("Unexpected GLSL header when enabling FF_USE_FMA");
  source.insert(lineEnd + 1, "#define FF_USE_FMA 1\n");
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

inline const char* pipelineCacheSuffix(bool fmaDisabled) noexcept {
  return fmaDisabled ? "-dekker" : "";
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
  if (m.x < 0.70710678) { m = ff_mul_f32(m, 2.0); e -= 1; }
  // u = (m - 1) / (m + 1), |u| <= 0.1716; ln(m) = 2*u*(1 + u^2/3 + ... + u^18/19)
  vec2 u = ff_div(ff_sub(m, vec2(1.0, 0.0)), ff_add(m, vec2(1.0, 0.0)));
  vec2 u2 = ff_mul(u, u);
  vec2 p = vec2(0.0526315793, -3.92135824e-10);
  p = ff_add(ff_mul(p, u2), vec2(0.0588235296, -2.19134724e-10));
  p = ff_add(ff_mul(p, u2), vec2(0.0666666701, -3.47693763e-09));
  p = ff_add(ff_mul(p, u2), vec2(0.0769230798, -2.86560797e-09));
  p = ff_add(ff_mul(p, u2), vec2(0.0909090936, -2.70930212e-09));
  p = ff_add(ff_mul(p, u2), vec2(0.111111112,  -8.27842295e-10));
  p = ff_add(ff_mul(p, u2), vec2(0.142857149,  -6.386212e-09));
  p = ff_add(ff_mul(p, u2), vec2(0.200000003,  -2.98023228e-09));
  p = ff_add(ff_mul(p, u2), vec2(0.333333343,  -9.93410776e-09));
  p = ff_add(ff_mul(p, u2), vec2(1.0, 0.0));
  vec2 lnm = ff_mul(ff_mul_f32(u, 2.0), p);
  return ff_add(lnm, ff_mul(ff_from_i32(e), FF_LN2));
}
vec2 ff_log10(vec2 a) { return ff_mul(ff_ln(a), FF_INV_LN10); }
)glsl";

// --- High-precision float-float sin/cos and atan2 (precomputed factorial reciprocals) ---
inline constexpr char trigGlsl[] = R"glsl(
const vec2 FF_PI      = vec2(3.1415927410125732421875, -8.742278012618954e-08);
const vec2 FF_TAU     = vec2(6.283185482025146484375,  -1.748455602523791e-07);
const vec2 FF_HALF_PI = vec2(1.5707963705062866210938, -4.371139006309477e-08);
vec4 ff_cos_sin(vec2 x) {
  vec2 qf = ff_div(x, FF_HALF_PI);
  float kf = roundEven(qf.x);
  int q = int(kf);
  const float P1 = 1.57079637050628662109375;
  const float P2 = -4.3711388286737928865477442741394e-08;
  const float P3 = -1.7763568394002505e-15;
  vec2 r = ff_sub(x, ff_mul_f32(vec2(P1, P2), kf));
  r = ff_sub(r, ff_two_prod(P3, kf));
  vec2 r2 = ff_mul(r, r);
  vec2 c = vec2(2.08767559e-09, 1.10828391e-16);
  c = ff_sub(vec2(2.755732e-07, -7.57511221e-15), ff_mul(c, r2));
  c = ff_sub(vec2(2.48015876e-05, -3.40699609e-13), ff_mul(c, r2));
  c = ff_sub(vec2(0.00138888892, -3.36310944e-11), ff_mul(c, r2));
  c = ff_sub(vec2(0.0416666679, -1.24176347e-09), ff_mul(c, r2));
  c = ff_sub(vec2(0.5, 0.0), ff_mul(c, r2));
  c = ff_sub(vec2(1.0, 0.0), ff_mul(c, r2));
  vec2 s = vec2(1.60590444e-10, -5.35252651e-18);
  s = ff_sub(vec2(2.50521079e-08, 4.41762304e-16), ff_mul(s, r2));
  s = ff_sub(vec2(2.75573188e-06, 3.79357122e-14), ff_mul(s, r2));
  s = ff_sub(vec2(0.000198412701, -2.72559687e-12), ff_mul(s, r2));
  s = ff_sub(vec2(0.00833333377, -4.34617203e-10), ff_mul(s, r2));
  s = ff_sub(vec2(0.166666672, -4.96705388e-09), ff_mul(s, r2));
  s = ff_mul(r, ff_sub(vec2(1.0, 0.0), ff_mul(s, r2)));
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

} // namespace float_float
