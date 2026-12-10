// EXPECT: error whose arguments are all template parameters is not more specialized than the template
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct W { T v; };
template <typename T, uint N> struct W<T, N> { T v; T w; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
