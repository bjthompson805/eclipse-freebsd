// EXPECT: error the function attribute "noreturn" is not lowered
// Refs #416
#include <metal_stdlib>
using namespace metal;
struct S {
	float v;
	__attribute__((noreturn)) float get() const { return v; }
};
kernel void k(device float* out [[buffer(0)]]) { S s; s.v = 1.0f; out[0] = s.get(); }
