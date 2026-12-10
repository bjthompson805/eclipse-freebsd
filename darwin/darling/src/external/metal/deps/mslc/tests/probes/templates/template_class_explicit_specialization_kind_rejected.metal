// EXPECT: error argument 2 of an explicit specialization of the class template "Box" has to be a constant
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct Box { T v; };
template <> struct Box<float, int> { float v; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
