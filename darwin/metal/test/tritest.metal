// The first triangle on the M5 (metal_draw, mesa-aurora m5-metal
// src/aurora/metal). No vertex buffers: positions from the vertex id.
// The triangle (-1,-1) (1,-1) (-1,1) in normalized device coordinates
// (Metal's y points up) covers the lower-left half of the target.
#include <metal_stdlib>
using namespace metal;

struct VOut {
    float4 pos [[position]];
    float4 colour;
};

// vertex 0 (-1,-1) red, 1 (1,-1) green, 2 (-1,1) blue; computed, not
// indexed out of constant arrays
vertex VOut tri_vs(uint vid [[vertex_id]])
{
    VOut o;
    o.pos = float4(vid == 1 ? 1.0 : -1.0, vid == 2 ? 1.0 : -1.0, 0, 1);
    o.colour = float4(vid == 0, vid == 1, vid == 2, 1);
    return o;
}

// tri_vs's triangle at any base vertex, coloured by the draw's base vertex
// and base instance (red, green = the value / 255): indirect draws read
// both from their arguments on the GPU
vertex VOut tri_vs_bases(uint vid [[vertex_id]],
                         uint bv [[base_vertex]],
                         uint bi [[base_instance]])
{
    uint v = vid - bv;
    VOut o;
    o.pos = float4(v == 1 ? 1.0 : -1.0, v == 2 ? 1.0 : -1.0, 0, 1);
    o.colour = float4(bv / 255.0, bi / 255.0, 0, 1);
    return o;
}

// The same triangle from a vertex buffer: metal_draw's test vertex
// descriptor is one interleaved buffer, stride 12, of a float2 position
// (attribute 0) and an RGBA8 normalized colour (attribute 1).
struct VIn {
    float2 pos [[attribute(0)]];
    float4 colour [[attribute(1)]];
};

vertex VOut tri_vs_vb(VIn in [[stage_in]])
{
    VOut o;
    o.pos = float4(in.pos, 0, 1);
    o.colour = in.colour;
    return o;
}

// Depth: metal_draw's depth mode. One interleaved buffer, stride 16, of a
// float3 position (attribute 0, at 0) and an RGBA8 normalized colour
// (attribute 1, at 12); three draws of three vertices each into a 64x64
// Depth32Float attachment (clear 1.0, test LESS, writes on), coloured by
// tri_fs_colour.
struct VIn3 {
    float3 pos [[attribute(0)]];
    float4 colour [[attribute(1)]];
};

vertex VOut tri_vs_depth(VIn3 in [[stage_in]])
{
    VOut o;
    o.pos = float4(in.pos, 1);
    o.colour = in.colour;
    return o;
}

// a constant colour: the first check
fragment float4 tri_fs_flat(VOut in [[stage_in]])
{
    return float4(1, 0.5, 0.25, 1);
}

// half-transparent, for metal_draw's alpha blending (src alpha,
// 1 - src alpha) over the clear colour (0, 0, 0, 1): (128, 64, 32, 255)
fragment float4 tri_fs_blend(VOut in [[stage_in]])
{
    return float4(1, 0.5, 0.25, 0.5);
}

// a texture in the fragment stage: metal_draw's texture 0 is 64x64 RGBA8
// holding (4x, 4y, 128, 255); sampler 0 nearest. [[position]] / 64 lands
// on the texel under the pixel.
fragment float4 tri_fs_tex(VOut in [[stage_in]],
                           texture2d<float> t [[texture(0)]],
                           sampler s [[sampler(0)]])
{
    return t.sample(s, in.pos.xy / 64.0);
}

// the interpolated vertex colour: varyings
fragment float4 tri_fs_colour(VOut in [[stage_in]])
{
    return in.colour;
}

// two colour targets: the vertex colour at 0, its complement (alpha kept)
// at 1
struct MRTOut {
    float4 colour [[color(0)]];
    float4 complement [[color(1)]];
};

fragment MRTOut tri_fs_mrt(VOut in [[stage_in]])
{
    MRTOut o;
    o.colour = in.colour;
    o.complement = float4(1 - in.colour.rgb, in.colour.a);
    return o;
}

// four colour targets (a G-buffer's shape): the vertex colour, a constant
// with values past 1 (for a float target), the complement, and the colour's
// blue as grey
struct MRT4Out {
    float4 colour [[color(0)]];
    float4 wide [[color(1)]];
    float4 complement [[color(2)]];
    float4 grey [[color(3)]];
};

fragment MRT4Out tri_fs_mrt4(VOut in [[stage_in]])
{
    MRT4Out o;
    o.colour = in.colour;
    o.wide = float4(2.5, -1.0, 0.25, 1);
    o.complement = float4(1 - in.colour.rgb, in.colour.a);
    o.grey = float4(in.colour.bbb, 1);
    return o;
}

// An indirect command buffer encoded on the GPU, the shape of WoW's ICB
// kernel: draws only (the pipeline and buffers inherited), the primitive type
// from a constant buffer, an index buffer pointer chosen by the kernel, and
// the execution range written for executeCommandsInBuffer:indirectBuffer:.
// Command 0: tri_vs_bases' triangle with vertexStart 6, baseInstance 9;
// command 1: indexed, uint indices from indices + 2, baseVertex 5,
// baseInstance 4; command 2 left empty. The range: {1, 1}.
struct ICBArgs {
    command_buffer cb [[id(0)]];
};

kernel void icb_encode(device ICBArgs *icb [[buffer(0)]],
                       device const uint *indices [[buffer(1)]],
                       device MTLIndirectCommandBufferExecutionRange *range [[buffer(2)]],
                       constant primitive_type *type [[buffer(3)]],
                       uint i [[thread_position_in_grid]])
{
    render_command c(icb->cb, i);
    if (i == 0)
        c.draw_primitives(*type, 6, 3, 1, 9);
    else if (i == 1)
        c.draw_indexed_primitives(*type, 3, indices + 2, 1, 5, 4);
    if (i == 0) {
        range->location = 1;
        range->length = 1;
    }
}
