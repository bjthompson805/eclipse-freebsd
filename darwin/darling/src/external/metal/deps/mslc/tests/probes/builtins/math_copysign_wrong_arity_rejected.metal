// EXPECT: error copysign takes 2 arguments, and this call passes 1
#include <metal_stdlib>
using namespace metal;
kernel void math_copysign_arity(device float* o [[buffer(0)]], uint i [[thread_position_in_grid]])
{
    o[i] = copysign(1.0f);
}
