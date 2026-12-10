// EXPECT: valid
// Refs #416: a member function takes the attributes that steer inlining ahead of it, in any order with its
// specifiers, as a helper function does (the shape METAL_FUNC and similar macros expand to).
#include <metal_stdlib>
using namespace metal;
#define ALWAYS_INLINE [[maybe_unused]] inline __attribute__((always_inline))
struct S {
	float v;
	ALWAYS_INLINE static float twice(float x) { return x + x; }
	[[maybe_unused]] float get() const { return v; }
	__attribute__((always_inline)) inline float thrice() const { return v * 3.0f; }
};
kernel void k(device float* out [[buffer(0)]])
{
	S s;
	s.v = 1.0f;
	out[0] = S::twice(s.get()) + s.thrice();
}
