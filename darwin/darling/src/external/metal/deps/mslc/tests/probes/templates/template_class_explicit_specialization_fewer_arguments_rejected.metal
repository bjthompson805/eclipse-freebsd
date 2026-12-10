// EXPECT: error gives 1 arguments, and the template takes 2; spell them all, as a default is not applied
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, typename U = int> struct Box { T v; };
template <> struct Box<float> { float v; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
