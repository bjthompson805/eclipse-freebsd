// EXPECT: valid
// An 8-bit operand saturates at 8 bits, absdiff of signed chars returns uchar, and ctz of a narrow
// value widens it, sets a bit just past its width and narrows the count again.
// DISASM: OpConstant %char 127
// DISASM: OpConstant %uchar 255
// DISASM-MATCH: OpBitcast %uchar
// DISASM-MATCH: OpExtInst %uint %[0-9]+ FindILsb %
// DISASM: OpConstant %uint 256
#include <metal_stdlib>
using namespace metal;
kernel void math_int8_builtins(
    device const char* s [[buffer(0)]],
    device const uchar* u [[buffer(1)]],
    device char* sout [[buffer(2)]],
    device uchar* uout [[buffer(3)]],
    uint i [[thread_position_in_grid]])
{
    sout[2 * i] = addsat(s[i], s[i + 1]);
    sout[2 * i + 1] = min3(s[i], s[i + 1], s[i + 2]);
    uout[4 * i] = subsat(u[i], u[i + 1]);
    uout[4 * i + 3] = addsat(u[i], u[i + 1]);
    uout[4 * i + 1] = absdiff(s[i], s[i + 1]);
    uout[4 * i + 2] = ctz(u[i]);
}
