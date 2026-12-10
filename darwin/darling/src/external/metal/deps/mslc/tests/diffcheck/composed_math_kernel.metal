#include <metal_stdlib>
using namespace metal;
// RUN: grid=64 local=8 seed=1 cases=3
// log10, exp10, tanpi, copysign and fdim are composed from other instructions; each has its own
// output so that the exact ones (copysign, fdim) stay bit-exact beside the inexact ones.
// Apple's tanpi is itself up to ~100 ULP out (tanpi(0.25f) = 0.9999972); mslc is within 1 ULP of 1.
// DIFFCHECK-ULP: tanpi_f 128
// DIFFCHECK-ULP: tanpi_h 64
// DIFFCHECK-ULP: copysign_f 0
// DIFFCHECK-ULP: copysign_h 0
// DIFFCHECK-ULP: fdim_f 0
// DIFFCHECK-ULP: fdim_h 0
kernel void k(device const float* a [[buffer(0)]], device const float* b [[buffer(1)]],
	device const half* ha [[buffer(2)]], device const half* hb [[buffer(3)]],
	device float* log10_f [[buffer(4)]], device float* exp10_f [[buffer(5)]], device float* tanpi_f [[buffer(6)]],
	device float* copysign_f [[buffer(7)]], device float* fdim_f [[buffer(8)]],
	device half* log10_h [[buffer(9)]], device half* exp10_h [[buffer(10)]], device half* tanpi_h [[buffer(11)]],
	device half* copysign_h [[buffer(12)]], device half* fdim_h [[buffer(13)]],
	uint i [[thread_position_in_grid]]) {
	log10_f[i] = log10(a[i]);
	exp10_f[i] = exp10(a[i]);
	tanpi_f[i] = tanpi(a[i]);
	copysign_f[i] = copysign(a[i], b[i]);
	fdim_f[i] = fdim(a[i], b[i]);
	log10_h[i] = log10(ha[i]);
	exp10_h[i] = exp10(ha[i]);
	tanpi_h[i] = tanpi(ha[i]);
	copysign_h[i] = copysign(ha[i], hb[i]);
	fdim_h[i] = fdim(ha[i], hb[i]);
}
