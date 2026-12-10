// EXPECT: error is declared after an instance of it was made
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Box { T v; };
kernel void k(device float* out [[buffer(0)]]) { Box<int> b; b.v = 1; out[0] = float(b.v); }
template <> struct Box<int> { int v; int w; };
