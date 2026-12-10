// EXPECT: valid
// REFLECT: { "kind": "StageOutput", "location": 0, "name": "uv", "type": "float4" }
// REFLECT: { "kind": "StageInput", "location": 0, "name": "uv", "type": "float4" }
// REFLECT-NOT: const float4
#include <metal_stdlib>
using namespace metal;

struct VertexOut {
	float4 pos [[position]];
	const float4 uv [[user(uv)]];
};

struct FragIn {
	float4 uv [[user(uv)]];
};

vertex VertexOut vs_main() {
	VertexOut o = { float4(0.0, 0.0, 0.0, 1.0), float4(0.25, 0.5, 0.75, 1.0) };
	return o;
}

fragment float4 fs_main(FragIn in [[stage_in]]) {
	return in.uv;
}
