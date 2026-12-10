// EXPECT: error the instance "W<float,Box<float>>" matches
// Refs #416: a pattern argument that is an instance of another class template ends at ">>" without reading on into
// the body; it is a concrete argument, so it is for exactly that instance.
#include <metal_stdlib>
using namespace metal;
template <typename T> struct Box { T v; };
template <typename T, typename U> struct W { enum { k = 1 }; };
template <typename T> struct W<T, Box<float>> { enum { k = 2 }; T x; };
template <typename U> struct W<float, U> { enum { k = 3 }; };
kernel void k(device float* out [[buffer(0)]]) { out[0] = float(W<float, Box<float>>::k); }
