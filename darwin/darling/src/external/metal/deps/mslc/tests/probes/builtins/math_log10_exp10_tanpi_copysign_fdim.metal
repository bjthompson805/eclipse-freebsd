// EXPECT: valid
// These five have no GLSL.std.450 instruction; each is built from others, on float, half vectors
// and a scalar broadcast against a vector.
// DISASM-MATCH: OpExtInst %v4float %[0-9]+ Log2 %
// DISASM-MATCH: OpExtInst %v4float %[0-9]+ Exp2 %
// DISASM-MATCH: OpExtInst %float %[0-9]+ Tan %
// DISASM-MATCH: OpBitwiseAnd %v4uint %
// DISASM-MATCH: OpIsNan %v4bool %
// DISASM-MATCH: OpFConvert %v4half %
// DISASM-NOT: OpFRem
#include <metal_stdlib>
using namespace metal;
kernel void math_composed(
    device const float4* f [[buffer(0)]],
    device const half4* h [[buffer(1)]],
    device float4* fout [[buffer(2)]],
    device half4* hout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    float4 a = f[i];
    half4 b = h[i];
    fout[i] = log10(a) + exp10(a) + float4(tanpi(a.x)) + copysign(a, a.wzyx) + fdim(a, 0.5f);
    hout[i] = log10(b) + exp10(b) + half4(tanpi(b.x)) + copysign(b, b.wzyx) + fdim(b, half4(0.5h));
    fout[i + 1] = metal::fast::log10(a) + metal::precise::exp10(a) + metal::fast::tanpi(a);
}
