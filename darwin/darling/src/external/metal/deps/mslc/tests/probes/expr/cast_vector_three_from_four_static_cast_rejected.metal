// EXPECT: error a vector of 4 components cannot be converted to one of 3
//
// Apple rejects static_cast<float3>(v4) ("static_cast from 'float4' (vector of 4
// 'float' values) to 'float3' (vector of 3 'float' values) is not allowed"): a
// static_cast only converts, where float3(v4) is a C-style cast.
kernel void cast_vector_three_from_four_static_cast_rejected(device float* out [[buffer(0)]], constant float4* in [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    float3 v = static_cast<float3>(in[i]);
    out[i] = v.x;
}
