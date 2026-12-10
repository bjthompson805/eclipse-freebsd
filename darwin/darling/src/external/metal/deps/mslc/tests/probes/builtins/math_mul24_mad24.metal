// EXPECT: valid
// Only the low 24 bits of each factor count: masked when unsigned, sign-extended from bit 23 when signed.
// DISASM: OpConstant %uint 16777215
// DISASM: OpShiftRightArithmetic %int
// DISASM-MATCH: OpIMul %uint
kernel void math_mul24_mad24(
    device const int* s [[buffer(0)]],
    device const uint* u [[buffer(1)]],
    device int* sout [[buffer(2)]],
    device uint* uout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    sout[2 * i] = mul24(s[i], s[i + 1]);
    sout[2 * i + 1] = mad24(s[i], s[i + 1], s[i + 2]);
    uout[2 * i] = mul24(u[i], u[i + 1]);
    uout[2 * i + 1] = mad24(u[i], u[i + 1], u[i + 2]);
}
