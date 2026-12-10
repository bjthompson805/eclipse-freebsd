// EXPECT: error cannot be narrowed to the underlying type
#include <metal_stdlib>
using namespace metal;
enum class E : uchar { A = 256 };
kernel void k(device int* out [[buffer(0)]]) { out[0] = 1; }
