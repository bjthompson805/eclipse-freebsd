// EXPECT: error has to be in the namespace of the template
// Refs #416
#include <metal_stdlib>
using namespace metal;
namespace N { template <typename T> struct Box { T v; }; }
using N::Box;
template <> struct Box<int> { int v; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = 1.0f; }
