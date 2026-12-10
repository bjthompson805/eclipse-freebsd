// EXPECT: valid
// ctz is FindILsb, with 32 for a zero 32-bit operand, and a set bit past the width of a narrower one.
// DISASM-MATCH: OpExtInst %uint %[0-9]+ FindILsb %
// DISASM: OpConstant %uint 32
// DISASM: OpConstant %uint 65536
kernel void math_ctz(
    device const uint* u [[buffer(0)]],
    device const short* s [[buffer(1)]],
    device uint* uout [[buffer(2)]],
    device ushort* sout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    uout[i] = ctz(u[i]);
    sout[i] = ctz(s[i]);
}
