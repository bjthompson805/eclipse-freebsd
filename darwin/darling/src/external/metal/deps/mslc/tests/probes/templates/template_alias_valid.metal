// EXPECT: valid
// DISASM: %float_7 
// Refs #416: an alias template is a typedef per set of arguments, read where it is named: as a type, as a
// constructor, in a signature, in a namespace and over a member type of a class template instance.
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct Helper;
template <> struct Helper<float, 2> { using Type = float2; };
template <> struct Helper<float, 4> { using Type = float4; };
template <typename T> using V2 = vec<T, 2>;
template <typename T> using Same = T;
template <typename T, uint N> using Vec = typename Helper<T, N>::Type;
namespace N { template <typename T> using Pair = vec<T, 2>; }
V2<float> swap2(V2<float> v) { return V2<float>(v.y, v.x); }
Vec<float, 4> widen(Vec<float, 2> v) { return Vec<float, 4>(v.x, v.y, 7.0f, 1.0f); }
kernel void k(device float4* out [[buffer(0)]])
{
	Same<float> s = 1.0f;
	N::Pair<float> p = N::Pair<float>(s, 2.0f);
	out[0] = widen(swap2(p));
}
