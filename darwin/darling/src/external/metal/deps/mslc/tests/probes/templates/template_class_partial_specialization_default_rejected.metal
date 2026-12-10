// EXPECT: error a template parameter of a partial specialization of the class template "W" needs a name, and takes no default
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct W { T v; };
template <typename T, typename U = int> struct W<T, 2> { T v; U w; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
