// Kernels for metal_run (mesa-aurora m5-metal, src/aurora/metal/metal_run.c):
// buffer 0 holds 0..N-1, buffer 1 receives out[i] = in[i] * MUL + ADD.
#include <metal_stdlib>
using namespace metal;

// metal_run runtest.metallib store_id N 1,0
kernel void store_id(device uint *out [[buffer(1)]],
                     uint id [[thread_position_in_grid]])
{
    out[id] = id;
}

// metal_run runtest.metallib mul_add N 3,7
kernel void mul_add(device const uint *in [[buffer(0)]],
                    device uint *out [[buffer(1)]],
                    uint id [[thread_position_in_grid]])
{
    out[id] = in[id] * 3 + 7;
}

// The factors from a constant buffer (metal_run's buffer 2 holds {5, 11}):
// uniform work the compiler hoists into the constant program.
// metal_run runtest.metallib cmul N 5,11
struct factors { uint mul, add; };
kernel void cmul(device const uint *in [[buffer(0)]],
                 device uint *out [[buffer(1)]],
                 constant factors &k [[buffer(2)]],
                 uint id [[thread_position_in_grid]])
{
    out[id] = in[id] * k.mul + k.add;
}

// Texel reads: metal_run's texture 0 is 64 x N/64 R32Uint holding i*2+1.
// metal_run runtest.metallib tex_read N 2,1
kernel void tex_read(texture2d<uint, access::read> t [[texture(0)]],
                     device uint *out [[buffer(1)]],
                     uint id [[thread_position_in_grid]])
{
    out[id] = t.read(uint2(id % 64, id / 64)).x;
}

// Sampling at texel centres, nearest: texture 1 is 64 x N/64 R32Float
// holding i*4+3, sampler 0 nearest and clamped. Its size from the texture.
// metal_run runtest.metallib tex_sample N 4,3
kernel void tex_sample(texture2d<float> t [[texture(1)]],
                       sampler s [[sampler(0)]],
                       device uint *out [[buffer(1)]],
                       uint id [[thread_position_in_grid]])
{
    float2 size = float2(t.get_width(), t.get_height());
    float2 uv = (float2(id % 64, id / 64) + 0.5) / size;
    out[id] = uint(t.sample(s, uv, level(0)).x);
}

// Texel writes: texture 2 is 64 x N/64 R32Uint, each texel written id*5+1
// (indium_test reads it back with getBytes).
kernel void tex_write(texture2d<uint, access::write> t [[texture(2)]],
                      uint id [[thread_position_in_grid]])
{
    t.write(uint4(id * 5 + 1), uint2(id % 64, id / 64));
}

// Threadgroup memory and a barrier: each group of 64 reversed.
// metal_run runtest.metallib tg_reverse N rev64
kernel void tg_reverse(device const uint *in [[buffer(0)]],
                       device uint *out [[buffer(1)]],
                       uint id [[thread_position_in_grid]],
                       uint lid [[thread_position_in_threadgroup]])
{
    threadgroup uint tmp[64];
    tmp[lid] = in[id];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[id] = tmp[63 - lid];
}

// The grid's size as the kernel sees it, for indirect dispatches (whose
// size only the GPU knows): out[id] = id + 1000 * threadgroups (x) +
// 1000000 * threads per grid (x).
kernel void grid_size(device uint *out [[buffer(1)]],
                      uint id [[thread_position_in_grid]],
                      uint groups [[threadgroups_per_grid]],
                      uint threads [[threads_per_grid]])
{
    out[id] = id + 1000 * groups + 1000000 * threads;
}

// A copy on the GPU (mtltest: indirect arguments that only the GPU wrote).
kernel void copy_words(device const uint *in [[buffer(0)]],
                       device uint *out [[buffer(1)]],
                       uint id [[thread_position_in_grid]])
{
    out[id] = in[id];
}
