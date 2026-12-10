// EXPECT: valid
// A 16-bit operand saturates at 16 bits.
// DISASM: OpConstant %short 32767
// DISASM: OpConstant %ushort 65535
kernel void math_addsat_short(
    device const short* s [[buffer(0)]],
    device const ushort* u [[buffer(1)]],
    device short* sout [[buffer(2)]],
    device ushort* uout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    sout[i] = addsat(s[i], s[i + 1]);
    uout[i] = addsat(u[i], u[i + 1]);
}
