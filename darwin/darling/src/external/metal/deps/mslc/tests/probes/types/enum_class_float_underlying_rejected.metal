// EXPECT: error the underlying type of a scoped enum has to be an integer type
#include <metal_stdlib>
using namespace metal;
enum class E : float { A };
kernel void k(device int* out [[buffer(0)]]) { out[0] = 1; }
