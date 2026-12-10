// EXPECT: valid
// DISASM: OpConvertSToF %float %int_5
// DISASM-NOT: OpConvertSToF %float %int_1
// Refs #416: an enumerator of a struct hides a file-scope constant in the struct's member function templates.
#include <metal_stdlib>
using namespace metal;
constant int A = 1;
struct Q {
	enum { A = 5 };
	template <typename U> float g(U) const { return float(A); }
	float z;
};
kernel void k(device float* out [[buffer(0)]]) { Q q; q.z = 0.0f; out[0] = q.g(2); }
