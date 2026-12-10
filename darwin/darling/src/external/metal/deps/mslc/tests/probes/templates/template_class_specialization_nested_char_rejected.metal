// EXPECT: error that is or contains char or signed char is not lowered
// Refs #416: the same at any depth: S<W<signed char>> must not be chosen for S<W<char>>.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct W { T v; };
template <typename T> struct S { static int v() { return 1; } };
template <> struct S<W<W<signed char>>> { static int v() { return 22; } };
kernel void k(device int* out [[buffer(0)]]) { out[0] = S<W<W<char>>>::v(); }
