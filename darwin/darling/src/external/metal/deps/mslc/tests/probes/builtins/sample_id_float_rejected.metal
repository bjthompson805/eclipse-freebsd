// EXPECT: error [[sample_id]], which has to be a uint or ushort scalar
#include <metal_stdlib>
using namespace metal;
struct In { float4 position [[position]]; };
fragment float4 f(In in [[stage_in]], float s [[sample_id]]) { return float4(s); }
