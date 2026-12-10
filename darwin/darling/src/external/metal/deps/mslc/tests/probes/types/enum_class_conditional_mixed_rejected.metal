// EXPECT: error cannot mix scoped enum E with another type
#include <metal_stdlib>
using namespace metal;
enum class E : int { A, B = 5 };
enum class U : int { P };
kernel void k(device int* out [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	out[0] = static_cast<int>(i ? E::A : 1);
}
