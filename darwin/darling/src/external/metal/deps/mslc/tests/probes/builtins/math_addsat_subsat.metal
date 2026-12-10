// EXPECT: valid
// Unsigned saturation compares the wrapped result; signed saturation tests for overflow by sign.
// DISASM: OpULessThan
// DISASM: OpUGreaterThan
// DISASM-MATCH: OpBitwiseAnd %int
// DISASM: OpConstant %int 2147483647
// DISASM: OpConstant %int -2147483648
kernel void math_addsat_subsat(
    device const int* s [[buffer(0)]],
    device const uint* u [[buffer(1)]],
    device int* sout [[buffer(2)]],
    device uint* uout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    sout[2 * i] = addsat(s[i], s[i + 1]);
    sout[2 * i + 1] = subsat(s[i], s[i + 1]);
    uout[2 * i] = addsat(u[i], u[i + 1]);
    uout[2 * i + 1] = subsat(u[i], u[i + 1]);
}
