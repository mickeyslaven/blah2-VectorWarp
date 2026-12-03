#pragma once
inline constexpr const char* finitePositiveLogShader=R"glsl(
// All finite positive float-float values via high-precision ff_log10. Zero FP64.
vec2 finitePositiveLog10(vec2 x){
 return ff_log10(x);
}
)glsl";
