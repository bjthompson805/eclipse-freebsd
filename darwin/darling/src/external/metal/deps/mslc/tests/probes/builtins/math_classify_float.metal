// EXPECT: valid
// DISASM: OpIsNan
// DISASM: OpIsInf
// DISASM: OpLogicalNot
// DISASM: OpLogicalOr
// DISASM-MATCH: OpBitcast %uint
// Metal: each is a bool for a scalar and a boolN for a vector; the value check is tools/diffcheck.
#include <metal_stdlib>
using namespace metal;
kernel void math_classify_float(device uint *o [[buffer(0)]], constant float4 *in [[buffer(1)]]) {
  float4 v = in[0];
  float4 w = in[1];
  o[0] = isnan(v.x) | (isinf(v.y) << 1) | (isfinite(v.z) << 2) | (isnormal(v.w) << 3) | (signbit(v.x) << 4)
    | (isordered(v.x, w.x) << 5) | (isunordered(v.y, w.y) << 6);
  bool4 a = isnan(v);
  bool4 b = isinf(v);
  bool4 c = isfinite(v);
  bool4 d = isnormal(v);
  bool4 e = signbit(v);
  bool4 f = isordered(v, w);
  bool4 g = isunordered(v, w);
  for (int i = 0; i < 4; ++i) {
    o[1 + i] = uint(a[i]) | (uint(b[i]) << 1) | (uint(c[i]) << 2) | (uint(d[i]) << 3) | (uint(e[i]) << 4)
      | (uint(f[i]) << 5) | (uint(g[i]) << 6);
  }
}
