// EXPECT: error a vector of 4 components cannot be converted to one of 3
//
// Apple rejects float3 v(v4) ("cannot initialize a variable of type 'thread
// float3' (vector of 3 'float' values) with an lvalue of type 'const constant
// float4' (vector of 4 'float' values)"): direct initialisation only converts,
// where float3(v4) is a C-style cast.
kernel void cast_vector_three_from_four_direct_init_rejected(device float* out [[buffer(0)]], constant float4* in [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    float3 v(in[i]);
    out[i] = v.x;
}
