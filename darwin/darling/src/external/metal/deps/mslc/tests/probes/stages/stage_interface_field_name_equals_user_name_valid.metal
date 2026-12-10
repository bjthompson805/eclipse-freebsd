// EXPECT: valid
// A field named like another field's [[user(...)]] name is not a collision: Apple's compiler accepts this
// struct (checked with its metal compiler on macOS 26.7.3) and gives the plain field the link name
// generated(1aDv4_f) and the other one user(a), so the two never pair with one another.
#include <metal_stdlib>
using namespace metal;

struct VOut {
	float4 p [[position]];
	float4 a;
	float4 b [[user(a)]];
};

vertex VOut vs_main() {
	VOut o;
	o.p = float4(1.0);
	o.a = float4(0.0);
	o.b = float4(0.0);
	return o;
}
