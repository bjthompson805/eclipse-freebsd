// EXPECT: valid
// DISASM-NOT: OpConvertFToS
// Refs #416: the same for a member function template of an explicit specialization.
#include <metal_stdlib>
using namespace metal;
typedef int T2;
template <typename X> struct S { float z; };
template <> struct S<float> {
	typedef float T2;
	template <typename U> float g(U) const { T2 y = 1.5f; return float(y); }
	float z;
};
kernel void k(device float* out [[buffer(0)]]) { S<float> s; s.z = 0.0f; out[0] = s.g(1); }
