// EXPECT: valid
// DISASM-MATCH: OpVectorShuffle %v3int %[0-9]+ %[0-9]+ 0 1 2
//
// The C-style form of cast_vector_three_from_four_constructor, on an integer
// vector: Apple accepts (int3)v4 and keeps v4.xyz.
kernel void cast_vector_three_from_four_cast(device int* out [[buffer(0)]], constant int4* in [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    int3 v = (int3)in[i];
    out[i] = v.x + v.y + v.z;
}
