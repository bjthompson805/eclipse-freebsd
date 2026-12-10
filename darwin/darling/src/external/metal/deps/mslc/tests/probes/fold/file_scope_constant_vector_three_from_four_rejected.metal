// EXPECT: error a vector built from 4 components needs 3
//
// Apple accepts float3(float4(...)) in a file-scope constant and keeps .xyz, as
// in a function (cast_vector_three_from_four_constructor); mslc's constant folder
// refuses it (known-issues.md).
constant float3 c = float3(float4(1.0, 2.0, 3.0, 4.0));
kernel void file_scope_constant_vector_three_from_four_rejected(device float* out [[buffer(0)]],
    uint i [[thread_position_in_grid]])
{
    out[i] = c.x + c.y + c.z;
}
