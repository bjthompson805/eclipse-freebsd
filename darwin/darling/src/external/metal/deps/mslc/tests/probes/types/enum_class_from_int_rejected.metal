// EXPECT: error has the enum type E, and an integer does not convert to it
#include <metal_stdlib>
using namespace metal;
enum class E : int { A, B = 5 };
enum class U : int { P };
kernel void k(device int* out [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	E e = 1; out[0] = 0;
}
