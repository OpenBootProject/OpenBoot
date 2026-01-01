#include <metal_stdlib>
using namespace metal;
struct VO { float4 p [[position]]; };
vertex VO vv(uint v [[vertex_id]]) { VO o; o.p = float4(float(v&1), float(v>>1), 0, 1); return o; }
fragment void fa(texture2d<int, access::read_write> u [[texture(0)]]) { u.atomic_fetch_add(uint2(0,0), 1); }
