// EXPECT: valid
// sinh is composed from Exp (an overflow-free exponential and the Taylor series near zero, see emitComposedMath), on a
// float and, widened to float and narrowed, on a half vector.
// DISASM-MATCH: OpExtInst %float %[0-9]+ Exp %
// DISASM-MATCH: OpSelect %float %[0-9]+ %[0-9]+ %[0-9]+
// DISASM-MATCH: OpExtInst %v4float %[0-9]+ Exp %
// DISASM-MATCH: OpFConvert %v4half %[0-9]+
kernel void math_sinh(
    device const float* f [[buffer(0)]],
    device const half4* h [[buffer(1)]],
    device float* fout [[buffer(2)]],
    device half4* hout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    fout[i] = sinh(f[i]);
    hout[i] = sinh(h[i]);
}
