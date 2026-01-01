#include <metal_stdlib>
using namespace metal;
struct VO { float4 pos [[position]]; };
vertex VO vs(uint vid [[vertex_id]]) { VO o; o.pos = float4(float(vid & 1u) * 4.0 - 1.0, float(vid >> 1) * 4.0 - 1.0, 0.0, 1.0); return o; }
/* PS UAV store (draw_uav_only: RWBuffer / RWStructuredBuffer write from a pixel shader, colour output kept) */
fragment float4 fs_store(VO i [[stage_in]], device uint *b [[buffer(0)]])
{
    uint2 p = uint2(i.pos.xy);
    b[p.y * 64u + p.x] = p.x + p.y;
    return float4(1.0, 0.0, 0.0, 1.0);
}
/* PS UAV atomic without and with a result (atomic_instructions ps half) */
fragment float4 fs_atom(VO i [[stage_in]], device atomic_uint *a [[buffer(0)]], device uint *b [[buffer(1)]])
{
    uint2 p = uint2(i.pos.xy);
    atomic_fetch_add_explicit(&a[0], 1u, memory_order_relaxed);
    b[p.y * 64u + p.x] = atomic_fetch_max_explicit(&a[1], p.x, memory_order_relaxed);
    return float4(0.0, 1.0, 0.0, 1.0);
}
/* PS reads and writes a RW texture (uav_load: RWTexture2D<float>.Load in a pixel shader) */
fragment float4 fs_imgrw(VO i [[stage_in]], texture2d<float, access::read_write> t [[texture(0)]])
{
    uint2 p = uint2(i.pos.xy);
    float4 v = t.read(p);
    t.write(v + 1.0, p);
    return v;
}
/* PS UAV only: no colour target (draw_uav_only) */
fragment void fs_nocol(VO i [[stage_in]], device atomic_uint *a [[buffer(0)]])
{
    atomic_fetch_add_explicit(&a[0], 1u, memory_order_relaxed);
}
