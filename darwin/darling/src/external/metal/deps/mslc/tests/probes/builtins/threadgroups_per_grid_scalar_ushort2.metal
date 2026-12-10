// EXPECT: valid
// DISASM: BuiltIn NumWorkgroups
//
// A ushort2 is narrowed from the uvec3 builtin, as the other compute ids are.
#include <metal_stdlib>
using namespace metal;
kernel void k(device uint* out [[buffer(0)]], ushort2 b [[threadgroups_per_grid]],
              ushort2 i [[thread_position_in_grid]])
{
	out[i.x] = b.x * 100 + b.y;
}
