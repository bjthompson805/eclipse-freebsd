// EXPECT: error the template parameter "U" of a partial specialization of the class template "W" has to be an argument of it, once
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct W { T v; };
template <typename T, typename U> struct W<T, 2> { T v; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
