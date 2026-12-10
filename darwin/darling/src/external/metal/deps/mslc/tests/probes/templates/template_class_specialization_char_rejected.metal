// EXPECT: error that is or contains char or signed char is not lowered: mslc does not tell the two types apart
// Refs #416: S<char> and S<signed char> are different types in C++ and one here, so a specialization for either is refused.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct S { static int v() { return 1; } };
template <> struct S<signed char> { static int v() { return 22; } };
kernel void k(device int* out [[buffer(0)]]) { out[0] = S<char>::v(); }
