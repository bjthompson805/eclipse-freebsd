// EXPECT: error builtin "threadgroups_per_grid" is not available in a fragment function
#include <metal_stdlib>
using namespace metal;
struct In { float4 position [[position]]; };
fragment float4 f(In in [[stage_in]], uint3 n [[threadgroups_per_grid]])
{
	return float4(n.x);
}
