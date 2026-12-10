// EXPECT: error "Missing" is not a type in the class template instance named by "typename
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Box { typedef T Value; };
template <typename T> typename Box<float>::Missing make(T v) { return v; }
kernel void k(device float* out [[buffer(0)]]) { out[0] = make(1.0f); }
