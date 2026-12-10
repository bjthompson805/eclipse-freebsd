// EXPECT: error which depends on a function template parameter that is not deduced yet, is not lowered
// Refs #416: a member of an instance over a parameter has no type until the parameter is deduced, so it cannot
// be what a parameter is declared as.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Traits { typedef T Component; };
template <typename T> float first(typename Traits<T>::Component c) { return float(c); }
kernel void k(device float* out [[buffer(0)]]) { out[0] = first(1.0f); }
