// EXPECT: valid
// min3 and max3 are two chained min or max; median3 is max(min(a, b), min(max(a, b), c)). Floats use
// NMin and NMax, as min and max do; integers use SMin and UMin.
// DISASM-MATCH: OpExtInst %float %[0-9]+ NMin %
// DISASM-MATCH: OpExtInst %float %[0-9]+ NMax %
// DISASM-MATCH: OpExtInst %int %[0-9]+ SMax %
// DISASM-MATCH: OpExtInst %v2uint %[0-9]+ UMin %
kernel void math_min3_max3_median3(
    device const float* f [[buffer(0)]],
    device const int* s [[buffer(1)]],
    device const uint2* u [[buffer(2)]],
    device float* fout [[buffer(3)]],
    device int* sout [[buffer(4)]],
    device uint2* uout [[buffer(5)]],
    uint i [[thread_position_in_grid]])
{
    fout[3 * i] = fmin3(f[i], f[i + 1], f[i + 2]);
    fout[3 * i + 1] = fmax3(f[i], f[i + 1], f[i + 2]);
    fout[3 * i + 2] = fmedian3(f[i], f[i + 1], f[i + 2]);
    sout[3 * i] = min3(s[i], s[i + 1], s[i + 2]);
    sout[3 * i + 1] = max3(s[i], s[i + 1], s[i + 2]);
    sout[3 * i + 2] = median3(s[i], s[i + 1], s[i + 2]);
    uout[i] = min3(u[i], u[i + 1], u[i + 2]);
}
