// EXPECT: error [[threadgroups_per_grid]], which has to be a uint or ushort
#include <metal_stdlib>
using namespace metal;
kernel void k(device uint* out [[buffer(0)]], float3 n [[threadgroups_per_grid]])
{
	out[0] = (uint)n.x;
}
