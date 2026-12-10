// Pointer arithmetic and &b[i] as arguments to a helper's device pointer parameter, read and written,
// on float, a struct, float3 (16 bytes in Metal, 12 in SPIR-V) and packed_float3 (12).
// RUN: grid=16 local=8 seed=1 cases=3
#include <metal_stdlib>
using namespace metal;

struct Pair { float a; float b; };

float at(device const float* p, uint i) { return p[i]; }
float first(device const float* p) { return *p; }
float viaInner(device const float* p, uint i) { return at(p + 1, i) + at(p, i); }
float pairB(device const Pair* p, uint i) { return p[i].b + p->a; }
float tripleX(device const float3* p, uint i) { return p[i].x + p[i].z; }
float packedY(device const packed_float3* p, uint i) { return p[i].y; }
void bump(device float* p, float d) { p[0] = p[0] + d; }

kernel void k(device float* out [[buffer(0)]], device const float* in [[buffer(1)]],
              device const Pair* pairs [[buffer(2)]], device const float3* trip [[buffer(3)]],
              device const packed_float3* packed [[buffer(4)]], device float* scratch [[buffer(5)]],
              uint i [[thread_position_in_grid]])
{
    out[i] = at(in + i, 0) + at(&in[i], 0) * 2.0f + at(in + 3, i) * 3.0f + at(3 + in, i)
        + at(in - 1, i + 1) + first(in + i) + viaInner(in + 2, i);
    out[i + 16] = pairB(pairs + 1, i) + pairB(&pairs[i], 0) + tripleX(trip + 2, i) + tripleX(&trip[i], 1)
        + packedY(packed + 2, i);
    scratch[i] = in[i];
    bump(scratch + i, 1.5f);
    bump(&scratch[i], 2.0f);
}
