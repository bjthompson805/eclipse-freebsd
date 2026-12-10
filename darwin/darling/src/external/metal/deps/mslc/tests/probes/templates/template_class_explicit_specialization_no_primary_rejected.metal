// EXPECT: error an explicit specialization of the class template "Box" needs the class template declared above it
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <> struct Box<int> { int v; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
