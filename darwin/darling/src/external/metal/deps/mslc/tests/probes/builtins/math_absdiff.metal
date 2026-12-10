// EXPECT: valid
// absdiff of signed operands compares signed, subtracts both ways, selects, and returns the unsigned type.
// DISASM: OpSGreaterThan
// DISASM-MATCH: OpSelect %int %[0-9]+ %[0-9]+ %[0-9]+
// DISASM-MATCH: OpBitcast %uint
// DISASM: OpUGreaterThan
kernel void math_absdiff(
    device const int* s [[buffer(0)]],
    device const uint* u [[buffer(1)]],
    device uint* sout [[buffer(2)]],
    device uint2* uout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    sout[i] = absdiff(s[i], s[i + 1]);
    uout[i] = absdiff(uint2(u[i], u[i + 1]), uint2(u[i + 1], u[i]));
}
