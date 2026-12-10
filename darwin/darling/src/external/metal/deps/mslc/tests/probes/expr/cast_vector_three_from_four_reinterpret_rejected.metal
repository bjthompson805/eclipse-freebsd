// EXPECT: error a vector of 4 components cannot be converted to one of 3
//
// Apple accepts int3(v4) of a float4 and reinterprets the bytes, as as_type does:
// int3(float4(1.5, ...)).x is 1069547520, the bits of 1.5f. mslc refuses it rather
// than convert the values (known-issues.md).
kernel void cast_vector_three_from_four_reinterpret_rejected(device int* out [[buffer(0)]], constant float4* in [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    int3 v = int3(in[i]);
    out[i] = v.x;
}
