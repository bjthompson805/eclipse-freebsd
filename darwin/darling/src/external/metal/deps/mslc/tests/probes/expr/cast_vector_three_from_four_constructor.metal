// EXPECT: valid
// DISASM-MATCH: OpVectorShuffle %v3float %[0-9]+ %[0-9]+ 0 1 2
//
// Apple accepts float3(v4) and keeps the first three components: a float3 has the
// size of a float4, and Apple refuses a vector cast only between vectors of
// different sizes. Shipping skinning shaders build a position this way:
// float3(mul4x3(m, float4(p, 1.0))).
kernel void cast_vector_three_from_four_constructor(device float* out [[buffer(0)]], constant float4* in [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    float3 v = float3(in[i]);
    out[i * 3] = v.x;
    out[i * 3 + 1] = v.y;
    out[i * 3 + 2] = v.z;
}
