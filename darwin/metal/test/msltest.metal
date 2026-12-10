// msltest: a small Metal Shading Language file for checking that Apple's
// own compiler (Metal.xctoolchain's `metal`) runs natively under the Darwin
// layer and produces AIR that HakiOS's front end (air2nir) translates.
// A vertex and a fragment function in the style of WoW's shaders, and a
// compute kernel with threadgroup memory.
#include <metal_stdlib>
using namespace metal;

struct VSIn {
	float4 pos [[attribute(0)]];
	float2 uv [[attribute(1)]];
};

struct VSOut {
	float4 pos [[position]];
	float2 uv;
	float clip [[clip_distance]] [1];
};

struct Frame {
	float4x4 mvp;
	float4 clipPlane;
};

vertex VSOut vs_main(VSIn in [[stage_in]], constant Frame &f [[buffer(1)]])
{
	VSOut o;
	o.pos = f.mvp * in.pos;
	o.uv = in.uv;
	o.clip[0] = dot(in.pos, f.clipPlane);
	return o;
}

/* the fragment stage sees the interpolated outputs, not clip distances */
struct FSIn {
	float4 pos [[position]];
	float2 uv;
};

fragment float4 fs_main(FSIn in [[stage_in]], texture2d<float> tex [[texture(0)]],
    sampler s [[sampler(0)]])
{
	float4 c = tex.sample(s, in.uv);
	return float4(c.rgb * rsqrt(max(dot(c.rgb, c.rgb), 1e-6)), c.a);
}

kernel void cs_main(device float *out [[buffer(0)]], const device float *in [[buffer(1)]],
    uint tid [[thread_position_in_threadgroup]], uint gid [[thread_position_in_grid]])
{
	threadgroup float tmp[64];
	tmp[tid] = in[gid] * 2.0f;
	threadgroup_barrier(mem_flags::mem_threadgroup);
	out[gid] = tmp[63 - tid];
}
