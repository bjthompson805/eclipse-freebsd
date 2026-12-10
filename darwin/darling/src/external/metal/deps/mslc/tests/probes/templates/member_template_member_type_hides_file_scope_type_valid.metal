// EXPECT: valid
// DISASM-NOT: OpConvertFToS
// Refs #416: a typedef of a struct is found by its bare name in the struct's member function templates, where it
// hides a file-scope type of that name.
#include <metal_stdlib>
using namespace metal;
typedef int T;
struct Q {
	typedef float T;
	template <typename U> float g(U) const { T y = 1.5f; return float(y); }
	float z;
};
kernel void k(device float* out [[buffer(0)]]) { Q q; q.z = 0.0f; out[0] = q.g(1); }
