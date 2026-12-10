// EXPECT: error the template argument for "N" of "A" has to be a constant
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <int N> using A = vec<float, N>;
kernel void k(device float* out [[buffer(0)]]) { A<float> a; out[0] = 1.0f; }
