// EXPECT: error mul24 takes 32-bit integers
kernel void math_mul24_of_short_rejected(
    device const short* s [[buffer(0)]],
    device short* out [[buffer(1)]],
    uint i [[thread_position_in_grid]])
{
    out[i] = mul24(s[i], s[i + 1]);
}
