// EXPECT: error the template parameter "T" of a partial specialization of the class template "P" has to be an argument of it, once
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename A, typename B> struct P { A v; };
template <typename T> struct P<T, T> { T v; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
