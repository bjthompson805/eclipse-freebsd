// EXPECT: error the class template "P" is declared and not defined, and no specialization of it matches "P<float>"
// Refs #341, #416: a class template that is only declared has no instance of its own.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct P;
kernel void k(device float* out [[buffer(0)]]) { P<float> p; out[0] = 1.0f; }
