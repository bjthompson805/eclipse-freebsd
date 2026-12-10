// EXPECT: error builtin "sample_id" is not available in a vertex function
#include <metal_stdlib>
using namespace metal;
vertex float4 v(uint s [[sample_id]]) { return float4(float(s)); }
