// EXPECT: error a vector of 4 components cannot be converted to one of 3
//
// Apple rejects half3(v4) of a float4 ("from vector 'float4' (vector of 4 'float'
// values) to vector 'half3' (vector of 3 'half' values) of different size"). A
// 4-to-3 cast is taken only within one component type.
kernel void cast_vector_three_from_four_other_component_rejected(device float* out [[buffer(0)]], constant float4* in [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    half3 v = half3(in[i]);
    out[i] = float(v.x);
}
