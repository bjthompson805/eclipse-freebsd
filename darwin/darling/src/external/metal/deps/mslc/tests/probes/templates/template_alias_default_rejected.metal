// EXPECT: error a default argument of the alias template "V2" is not lowered
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T = float> using V2 = vec<T, 2>;
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
