// EXPECT: error partial specialization "W<T, 2>" is declared after an instance of it was made ("W<float,2>")
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct W { T v; };
kernel void k(device float* out [[buffer(0)]]) { W<float, 2> w; w.v = 1.0f; out[0] = w.v; }
template <typename T> struct W<T, 2> { T v; T w; };
