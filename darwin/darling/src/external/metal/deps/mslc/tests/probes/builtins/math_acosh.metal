// EXPECT: valid
// acosh is the GLSL.std.450 Acosh instruction, on a float and on a half vector.
// DISASM-MATCH: OpExtInst %float %[0-9]+ Acosh %
// DISASM-MATCH: OpExtInst %v4half %[0-9]+ Acosh %
kernel void math_acosh(
    device const float* f [[buffer(0)]],
    device const half4* h [[buffer(1)]],
    device float* fout [[buffer(2)]],
    device half4* hout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    fout[i] = acosh(f[i]);
    hout[i] = acosh(h[i]);
}
