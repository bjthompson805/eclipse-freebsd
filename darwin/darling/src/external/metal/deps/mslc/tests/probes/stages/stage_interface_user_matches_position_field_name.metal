// EXPECT: valid
// REFLECT: { "kind": "StageOutput", "location": 0, "name": "p", "type": "float4" }
// REFLECT: { "kind": "StageInput", "location": 0, "name": "p", "type": "float4" }
#include <metal_stdlib>
using namespace metal;

struct VOut {
	float4 p [[position]];
	float4 q [[user(p)]];
};

struct FragIn {
	float4 p [[position]];
	float4 q [[user(p)]];
};

vertex VOut vs_main() {
	VOut o;
	o.p = float4(0.0, 0.0, 0.0, 1.0);
	o.q = float4(1.0);
	return o;
}

fragment float4 fs_main(FragIn in [[stage_in]]) {
	return in.p + in.q;
}
