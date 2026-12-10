// EXPECT: valid
// DISASM: %float_7 
// Refs #416: an alias template over enable_if_t drops an overload whose condition fails, as the same type spelled
// in the signature does.
#include <metal_stdlib>
using namespace metal;
template <typename T> using Fl = enable_if_t<is_floating_point_v<T>, T>;
template <typename T> using In = enable_if_t<is_integral_v<T>, T>;
template <typename T> Fl<T> pick(T x) { return x + T(7.0); }
template <typename T> In<T> pick(T x) { return x / 2; }
kernel void k(device float* out [[buffer(0)]]) { out[0] = pick(3.0f) + float(pick(4)); }
