// EXPECT: valid
// DISASM: BuiltIn NumWorkgroups
// DISASM-NOT: BuiltIn WorkgroupId
//
// [[threadgroups_per_grid]] is the dispatch's threadgroup count, Vulkan's NumWorkgroups.
#include <metal_stdlib>
using namespace metal;
kernel void k(device uint* out [[buffer(0)]], uint3 n [[threadgroups_per_grid]],
              uint3 g [[thread_position_in_grid]])
{
	if (g.x == 0 && g.y == 0 && g.z == 0) {
		out[0] = n.x;
		out[1] = n.y;
		out[2] = n.z;
	}
}
