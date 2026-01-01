#include <metal_stdlib>
using namespace metal;
struct VO { float4 pos [[position]]; };
vertex VO vs(uint vid [[vertex_id]]) { VO o; o.pos = float4(float(vid & 1u) * 4.0 - 1.0, float(vid >> 1) * 4.0 - 1.0, 0.5, 1.0); return o; }
/* store + colour, early fragment tests ([earlydepthstencil]) */
[[early_fragment_tests]] fragment float4 fs_store_e(VO i [[stage_in]], device uint *b [[buffer(0)]])
{ uint2 p = uint2(i.pos.xy); b[p.y * 64u + p.x] = p.x + p.y; return float4(1.0, 0.0, 0.0, 1.0); }
/* store, no colour output */
fragment void fs_store_nc(VO i [[stage_in]], device uint *b [[buffer(0)]])
{ uint2 p = uint2(i.pos.xy); b[p.y * 64u + p.x] = p.x + p.y; }
/* store, no colour, early */
[[early_fragment_tests]] fragment void fs_store_nce(VO i [[stage_in]], device uint *b [[buffer(0)]])
{ uint2 p = uint2(i.pos.xy); b[p.y * 64u + p.x] = p.x + p.y; }
/* RW buffer: load then store (uav_load / RWByteAddressBuffer read in a pixel shader) */
fragment float4 fs_ldst(VO i [[stage_in]], device uint *b [[buffer(0)]])
{ uint2 p = uint2(i.pos.xy); uint v = b[p.x]; b[64u + p.x] = v + 1u; return float4(as_type<float>(v), 0.0, 0.0, 1.0); }
/* load only from a writable buffer, colour from it */
fragment float4 fs_ld(VO i [[stage_in]], device uint *b [[buffer(0)]])
{ uint2 p = uint2(i.pos.xy); uint v = b[p.y * 64u + p.x]; return float4(as_type<float>(v), 0.0, 0.0, 1.0); }
/* atomic counter with a result, early, no colour (OIT / append from the pixel stage) */
[[early_fragment_tests]] fragment void fs_atomret_e(VO i [[stage_in]], device atomic_uint *a [[buffer(0)]], device uint *b [[buffer(1)]])
{ uint2 p = uint2(i.pos.xy); uint s = atomic_fetch_add_explicit(&a[0], 1u, memory_order_relaxed); b[s] = p.x | (p.y << 16); }
/* per-pixel atomic add no result (histogram) */
fragment float4 fs_hist(VO i [[stage_in]], device atomic_uint *h [[buffer(0)]])
{ uint2 p = uint2(i.pos.xy); atomic_fetch_add_explicit(&h[p.x & 63u], 1u, memory_order_relaxed); return float4(0.0, 0.0, 1.0, 1.0); }
/* 2-D RW texture write only */
fragment float4 fs_texw(VO i [[stage_in]], texture2d<float, access::write> t [[texture(0)]])
{ uint2 p = uint2(i.pos.xy); t.write(float4(1.0, 0.5, 0.25, 1.0), p); return float4(0.0, 1.0, 0.0, 1.0); }
/* 2-D RW texture uint write, no colour */
fragment void fs_texwu(VO i [[stage_in]], texture2d<uint, access::write> t [[texture(0)]])
{ uint2 p = uint2(i.pos.xy); t.write(uint4(p.x, p.y, 0u, 1u), p); }
/* texture buffer write (RWBuffer<uint>) */
fragment float4 fs_tbufw(VO i [[stage_in]], texture_buffer<uint, access::write> t [[texture(0)]])
{ uint2 p = uint2(i.pos.xy); t.write(uint4(p.x + p.y), p.y * 64u + p.x); return float4(0.0, 1.0, 0.0, 1.0); }
