// EXPECT: valid
// DISASM: %float_7 
// DISASM-NOT: %float_3 
// Refs #416: an instance whose arguments an explicit specialization names reads the specialization (its field, its
// member functions, its member type and enumerator), and any other reads the primary.
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct Info;
template <> struct Info<float, 4> { typedef float4 Type; enum { kLength = 4 }; static float tag() { return 7.0f; } };
template <> struct Info<float, 2> { using Type = float2; enum { kLength = 2 }; static float tag() { return 7.0f; } };
template <typename T> struct Box { T v; T get() const { return v; } };
template <> struct Box<int> { int v; int w; int get() const { return v + w; } };
kernel void k(device float* out [[buffer(0)]])
{
	Info<float, 4>::Type a = float4(1.0f);
	Info<float, 2>::Type b = float2(2.0f);
	Box<int> bi;
	bi.v = 1;
	bi.w = 2;
	Box<float> bf;
	bf.v = 5.0f;
	out[0] = a.x + b.x + float(bi.get()) + bf.get() + float(Info<float, 4>::kLength) + Info<float, 2>::tag();
}
