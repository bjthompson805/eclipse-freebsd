// EXPECT: valid
// DISASM-NOT: OpFunction %int 
// Refs #416: a typedef, a using declaration and an enum in a struct body are the struct's own names, found as
// Struct::name and by their bare names inside the struct, where they hide a file-scope typedef of that name.
#include <metal_stdlib>
using namespace metal;
typedef int C;
struct S {
	typedef float C;
	using V = float2;
	enum { kN = 3 };
	enum E { eA = 5, eB };
	C v;
	V w;
	C get() const { return v + kN + eB; }
};
kernel void k(device float* out [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	S s;
	s.v = 2.0f;
	s.w = float2(1.0f);
	S::C c = s.get();
	S::V t = s.w;
	out[i] = c + t.y + S::kN + S::eA;
}
