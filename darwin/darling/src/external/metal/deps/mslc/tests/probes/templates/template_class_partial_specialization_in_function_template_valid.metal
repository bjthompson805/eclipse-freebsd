// EXPECT: valid
// DISASM: %float_9 
// Refs #416: a function template names instances of a declared-only primary, which its partial specializations define.
#include <metal_stdlib>
using namespace metal;
template <typename T, uint L> struct Widen;
template <typename T> struct Widen<T, 2> { static float tag() { return 9.0f; } };
template <typename T> struct Widen<T, 1> { static float tag() { return 1.0f; } };
template <typename T, uint L> float widenTag(T) { return Widen<T, L>::tag(); }
kernel void k(device float* out [[buffer(0)]])
{
	out[0] = widenTag<float, 2>(2.0f) + widenTag<int, 1>(1);
}
