// EXPECT: error "template <>" before the class template "Box" has to be followed by the arguments it is specialized for
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <> struct Box { int v; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
