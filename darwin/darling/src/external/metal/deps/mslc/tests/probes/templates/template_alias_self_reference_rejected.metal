// EXPECT: error the use of the alias template "A" nests deeper than 64 levels
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T> using A = A<T>;
kernel void k(device float* out [[buffer(0)]]) { A<int> a; out[0] = 1.0f; }
