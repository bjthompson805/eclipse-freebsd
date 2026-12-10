// EXPECT: error does not convert to it
#include <metal_stdlib>
using namespace metal;
enum class E : int { A, B = 5 };
enum class U : int { P };
kernel void k(device int* out [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	E e = E::A; e = U::P;
}
