// EXPECT: valid
// A float median3 whose third operand is NaN is the smaller of the first two (an observed behaviour, marked QUIRK
// in emitIntegerBuiltin): the median of two numbers and a NaN comes out of a select on OpIsNan of the third operand.
// An integer median3 has no such select.
// DISASM-MATCH: OpIsNan %bool %[0-9]+
// DISASM-MATCH: OpSelect %float %[0-9]+ %[0-9]+ %[0-9]+
kernel void math_median3_nan_third_operand(
    device const float* f [[buffer(0)]],
    device float* out [[buffer(1)]],
    uint i [[thread_position_in_grid]])
{
    out[i] = median3(f[i], f[i + 1], f[i + 2]);
}
