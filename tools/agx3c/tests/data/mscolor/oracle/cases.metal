#include <metal_stdlib>
using namespace metal;
struct VO { float4 p [[position]]; };
vertex VO vs(uint v [[vertex_id]]) { VO o; o.p = float4(float(v & 1u), float(v >> 1), 0.0, 1.0); return o; }
fragment float4 fs_col(constant float4 &c [[buffer(0)]]) { return c; }
struct SMO { float4 c [[color(0)]]; uint m [[sample_mask]]; };
fragment SMO fs_smask(float4 p [[position]]) { SMO o; o.c = float4(1.0); o.m = 5u; return o; }
