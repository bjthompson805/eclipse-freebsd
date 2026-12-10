// EXPECT: error the instance "W<int,2>" matches 2 specializations of "W", and none of them is more specialized
// Refs #416
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct W;
template <typename T> struct W<T, 2> { static int tag() { return 1; } };
template <uint N> struct W<int, N> { static int tag() { return 2; } };
kernel void k(device int* out [[buffer(0)]]) { out[0] = W<int, 2>::tag(); }
