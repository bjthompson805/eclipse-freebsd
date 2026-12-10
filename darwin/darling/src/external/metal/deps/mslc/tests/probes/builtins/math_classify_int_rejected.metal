// EXPECT: error isnan takes float or half scalars or vectors
#include <metal_stdlib>
using namespace metal;
kernel void math_classify_int_rejected(device uint *o [[buffer(0)]], constant int *in [[buffer(1)]]) {
  o[0] = isnan(in[0]);
}
