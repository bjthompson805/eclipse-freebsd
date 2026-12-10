// EXPECT: error an explicit specialization of the class template "Box" is declared and not defined here
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Box { T v; };
template <> struct Box<int>;
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
