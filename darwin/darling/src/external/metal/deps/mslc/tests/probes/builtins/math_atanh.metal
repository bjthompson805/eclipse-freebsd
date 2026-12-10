// EXPECT: valid
// atanh is the GLSL.std.450 Atanh instruction, on a float and on a half vector.
// DISASM-MATCH: OpExtInst %float %[0-9]+ Atanh %
// DISASM-MATCH: OpExtInst %v4half %[0-9]+ Atanh %
kernel void math_atanh(
    device const float* f [[buffer(0)]],
    device const half4* h [[buffer(1)]],
    device float* fout [[buffer(2)]],
    device half4* hout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    fout[i] = atanh(f[i]);
    hout[i] = atanh(h[i]);
}
