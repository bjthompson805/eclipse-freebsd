// EXPECT: error a dependent type written with "typename" is not lowered unless it names a member of a class template instance
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T> typename float make(T v) { return v; }
kernel void k(device float* out [[buffer(0)]]) { out[0] = make(1.0f); }
