// EXPECT: error a template template declaration is not lowered
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T> template <typename U> using V2 = vec<U, 2>;
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
