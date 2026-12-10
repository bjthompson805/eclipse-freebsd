// EXPECT: valid
// DISASM: %float_7 
// Refs #416: an alias template over a function template's parameter, in the return type (which deduction does not
// read) and in the body.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Traits;
template <> struct Traits<float3> { typedef float Component; };
template <typename T> using Scalar = typename Traits<T>::Component;
template <typename T, uint N> using Vec = vec<T, N>;
template <typename T> Vec<Scalar<T>, 4> widen(T v) { return Vec<Scalar<T>, 4>(v.x, v.y, v.z, 7.0f); }
kernel void k(device float4* out [[buffer(0)]]) { out[0] = widen(float3(1.0f)); }
