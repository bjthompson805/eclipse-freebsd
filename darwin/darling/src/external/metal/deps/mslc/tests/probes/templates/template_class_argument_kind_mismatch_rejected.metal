// EXPECT: error the template argument for "T" of "V" has to be a type
// Refs #416: a constant where a type is wanted is an error, not a crash.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct V { T x; };
kernel void k(device float* out [[buffer(0)]]) { V<3> a; out[0] = 1.0f; }
