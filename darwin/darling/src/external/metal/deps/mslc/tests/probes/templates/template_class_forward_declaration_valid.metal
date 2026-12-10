// EXPECT: valid
// Refs #416: a class template declared, declared again and then defined; a default the declaration gives is kept.
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N = 2> struct Pair;
template <typename T, uint N> struct Pair;
template <typename T, uint N> struct Pair { T v[N]; T first() const { return v[0]; } };
kernel void k(device float* out [[buffer(0)]])
{
	Pair<float> p;
	p.v[0] = 3.0f;
	p.v[1] = 4.0f;
	out[0] = p.first() + p.v[1];
}
