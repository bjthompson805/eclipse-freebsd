// EXPECT: error the alias template "V2" takes 1 arguments, and 2 are given
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T> using V2 = vec<T, 2>;
kernel void k(device float* out [[buffer(0)]]) { V2<float, 3> v = V2<float, 3>(1.0f); out[0] = v.x; }
