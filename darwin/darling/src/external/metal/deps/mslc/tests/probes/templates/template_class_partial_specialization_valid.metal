// EXPECT: valid
// DISASM: %float_10 
// DISASM: %float_20 
// DISASM: %float_100 
// Refs #416: the most specialized specialization an instance matches is the one it reads: the explicit one for
// <float, 2> over the partial <T, 2>, which is over the primary; the partial <int, N> binds N to its value.
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct W;
template <typename T> struct W<T, 4> { static T pick(T a) { return a; } static float tag() { return 4.0f; } };
template <typename T> struct W<T, 2> { static T pick(T a) { return a + a; } static float tag() { return 2.0f; } };
template <> struct W<float, 2> { static float pick(float a) { return a * 10.0f; } static float tag() { return 20.0f; } };
template <uint N> struct W<int, N> { static int pick(int a) { return int(N); } static float tag() { return 100.0f; } };
kernel void k(device float* out [[buffer(0)]])
{
	out[0] = W<float, 4>::pick(1.0f) + W<half, 2>::pick(1.0h) + W<float, 2>::pick(1.0f) + float(W<int, 7>::pick(1));
	out[1] = W<float, 4>::tag() + W<half, 2>::tag() + W<float, 2>::tag() + W<int, 3>::tag();
}
