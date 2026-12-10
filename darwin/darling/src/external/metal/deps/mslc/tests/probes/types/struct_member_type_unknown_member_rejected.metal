// EXPECT: error "S::kMissing" is not a parameter
// Refs #416
#include <metal_stdlib>
using namespace metal;
struct S {
	enum { kN = 1 };
	float v;
};
kernel void k(device float* out [[buffer(0)]]) { out[0] = S::kMissing; }
