// EXPECT: error that is built from the template parameter "N" is not lowered
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct W { T v; };
template <typename T, uint N> struct W<T, N + 1> { T v; T w; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
