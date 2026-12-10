// EXPECT: valid
// DISASM: OpIsNan
// DISASM: OpFConvert
// Metal: isfinite, isnormal and signbit of a half are taken in float, with the half's own least normal.
#include <metal_stdlib>
using namespace metal;
kernel void math_classify_half(device uint *o [[buffer(0)]], constant half4 *in [[buffer(1)]]) {
  half4 v = in[0];
  bool4 a = isnan(v);
  bool4 b = isinf(v);
  bool4 c = isfinite(v);
  bool4 d = isnormal(v);
  bool4 e = signbit(v);
  for (int i = 0; i < 4; ++i) {
    o[i] = uint(a[i]) | (uint(b[i]) << 1) | (uint(c[i]) << 2) | (uint(d[i]) << 3) | (uint(e[i]) << 4);
  }
  o[4] = isnan(v.x) | (isinf(v.y) << 1) | (isfinite(v.z) << 2) | (isnormal(v.w) << 3) | (signbit(v.x) << 4);
}
