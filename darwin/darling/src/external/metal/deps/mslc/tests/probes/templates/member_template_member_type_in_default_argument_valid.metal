// EXPECT: valid
// DISASM-NOT: OpConvertFToS
// Refs #416: a member type is found in a default template argument of a member function template, and the default
// is used by the member template of an explicit specialization too.
#include <metal_stdlib>
using namespace metal;
typedef int T;
typedef int T2;
struct Q {
	typedef float T;
	template <typename U, typename V = T> float g(U) const { V y = 1.5f; return float(y); }
	float z;
};
template <typename X> struct S { float z; };
template <> struct S<float> {
	typedef float T2;
	template <typename U, typename V = T2> float g(U) const { V y = 1.5f; return float(y); }
	float z;
};
kernel void k(device float* out [[buffer(0)]])
{
	Q q;
	q.z = 0.0f;
	S<float> s;
	s.z = 0.0f;
	out[0] = q.g(1) + s.g(2);
}
