// EXPECT: error a typedef of a pointer type is not supported
// Refs #416
#include <metal_stdlib>
using namespace metal;
struct S {
	typedef float* P;
	float v;
};
kernel void k(device float* out [[buffer(0)]]) { S s; s.v = 1.0f; out[0] = s.v; }
