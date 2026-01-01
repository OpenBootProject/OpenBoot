#include <metal_stdlib>
using namespace metal;
vertex float4 vs_g4(uint v [[vertex_id]], const device float4 *p [[buffer(0)]]) { return p[v]; }
fragment float4 fs_pstcb(float4 p [[position]], texture2d<uint, access::write> w [[texture(0)]], texture2d<float, access::read_write> rw [[texture(1)]], constant float4 *c [[buffer(0)]], device uint *b [[buffer(1)]]) {
  uint2 q = uint2(p.xy); w.write(uint4(q.x, q.y, 0u, 1u), q); rw.write(rw.read(q) + c[q.x & 3u], q); b[q.y * 64u + q.x] = q.x; return c[q.y & 3u]; }
