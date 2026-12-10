// EXPECT: error a vector of 4 components cannot be converted to one of 2
//
// Apple rejects float2(v4) ("from vector 'float4' (vector of 4 'float' values) to
// vector 'float2' (vector of 2 'float' values) of different size"), as it does
// (float4)v3 (cast_vector_of_a_different_width_rejected).
kernel void cast_vector_two_from_four_rejected(device float* out [[buffer(0)]], constant float4* in [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    float2 v = float2(in[i]);
    out[i] = v.x;
}
