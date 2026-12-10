// EXPECT: error redefinition of the partial specialization "W<U, 2>"
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct W { T v; };
template <typename T> struct W<T, 2> { T v; T w; };
template <typename U> struct W<U, 2> { U v; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
