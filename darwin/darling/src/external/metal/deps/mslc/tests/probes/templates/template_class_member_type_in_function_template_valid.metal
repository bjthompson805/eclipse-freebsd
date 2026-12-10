// EXPECT: valid
// DISASM: %float_7 
// Refs #416: "typename Instance<T>::Member" names a member type of an instance, in a function template's return
// type (not deduced from) and its body; "Instance<T>::kName" is a constant template argument there.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Traits;
template <> struct Traits<float3> { typedef float Component; enum { kLength = 3 }; };
template <> struct Traits<float4> { typedef float Component; enum { kLength = 4 }; };
template <typename T, uint L> struct Widen;
template <typename T> struct Widen<T, 3> { static float4 go(float3 s) { return float4(s, 7.0f); } };
template <typename T> struct Widen<T, 4> { static float4 go(float4 s) { return s; } };
template <typename T> typename Traits<T>::Component first(T v) { return v.x; }
template <typename T> float4 widen(T s)
{
	return Widen<typename Traits<T>::Component, Traits<T>::kLength>::go(s);
}
kernel void k(device float4* out [[buffer(0)]])
{
	out[0] = widen(float3(1.0f)) + widen(float4(2.0f)) + float4(first(float3(5.0f)));
}
