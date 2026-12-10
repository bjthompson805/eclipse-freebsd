// EXPECT: error redefinition of the explicit specialization "Box<int>"
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Box { T v; };
template <> struct Box<int> { int v; };
template <> struct Box<int> { int v; int w; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
