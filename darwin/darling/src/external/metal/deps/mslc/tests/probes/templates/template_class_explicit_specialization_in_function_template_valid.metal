// EXPECT: valid
// DISASM: %float_7 
// Refs #416: a function template names an instance whose specialization is declared above the function template.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Tag;
template <> struct Tag<float> { static float get() { return 7.0f; } };
template <> struct Tag<int> { static float get() { return 1.0f; } };
template <typename T> float tagOf(T) { return Tag<T>::get(); }
kernel void k(device float* out [[buffer(0)]])
{
	out[0] = tagOf(2.0f) + tagOf(1);
}
