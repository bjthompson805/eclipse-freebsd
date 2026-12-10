// EXPECT: error is declared and not defined, and no specialization of it matches "Helper<float,5>"
// Refs #416: the type an alias template names is read when it is used, so a member of an instance that does not
// exist is an error there.
#include <metal_stdlib>
using namespace metal;
template <typename T, uint N> struct Helper;
template <> struct Helper<float, 2> { using Type = float2; };
template <typename T, uint N> using Vec = typename Helper<T, N>::Type;
kernel void k(device float* out [[buffer(0)]]) { Vec<float, 5> v; out[0] = 1.0f; }
