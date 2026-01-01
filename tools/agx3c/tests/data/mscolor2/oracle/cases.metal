#include <metal_stdlib>
using namespace metal;
struct VO { float4 p [[position]]; float4 u [[user(l0)]]; };
vertex VO vs(uint v [[vertex_id]]) { VO o; o.p = float4(float(v & 1u), float(v >> 1), 0.0, 1.0); o.u = float4(float(v)); return o; }
fragment float4 f4(constant float4 &c [[buffer(0)]]) { return c; }
fragment float4 fv(VO u [[stage_in]], constant float4 &c [[buffer(0)]]) { return u.u * c; }
struct M2 { float4 a [[color(0)]]; float4 b [[color(1)]]; };
fragment M2 m2(constant float4 &c [[buffer(0)]]) { M2 o; o.a = c; o.b = c * 2.0; return o; }
struct M4 { float4 a [[color(0)]]; float4 b [[color(1)]]; float4 c [[color(2)]]; float4 d [[color(3)]]; };
fragment M4 m4(constant float4 &c [[buffer(0)]]) { M4 o; o.a = c; o.b = c * 2.0; o.c = c * 3.0; o.d = c * 4.0; return o; }
struct FD { float4 c [[color(0)]]; float d [[depth(any)]]; };
fragment FD fdep(constant float4 &c [[buffer(0)]]) { FD o; o.c = c; o.d = c.z; return o; }
fragment FD fdepv(VO u [[stage_in]], constant float4 &c [[buffer(0)]]) { FD o; o.c = u.u * c; o.d = u.u.x; return o; }
struct DO { float d [[depth(any)]]; };
fragment DO fdonly(constant float4 &c [[buffer(0)]]) { DO o; o.d = c.z; return o; }
fragment float4 fdisc(constant float4 &c [[buffer(0)]]) { if (c.w < 0.5) discard_fragment(); return c; }
fragment float4 fdiscv(VO u [[stage_in]], constant float4 &c [[buffer(0)]]) { if (u.u.x < c.w) discard_fragment(); return c; }
fragment M2 m2disc(constant float4 &c [[buffer(0)]]) { if (c.w < 0.5) discard_fragment(); M2 o; o.a = c; o.b = c * 2.0; return o; }
fragment FD fdepdisc(constant float4 &c [[buffer(0)]]) { if (c.w < 0.5) discard_fragment(); FD o; o.c = c; o.d = c.z; return o; }
fragment float4 fclip(VO u [[stage_in]], constant float4 &c [[buffer(0)]]) { if (u.u.y - c.x < 0.0) discard_fragment(); return c; }
