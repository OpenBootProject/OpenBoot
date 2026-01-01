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
fragment float4 fv2(VO u [[stage_in]], constant float4 &c [[buffer(0)]]) { return float4(u.u.x * c.x, u.u.y + c.y, u.u.z * u.u.w, u.u.x * c.w); }

struct VO8 { float4 p [[position]]; float4 a [[user(l0)]]; float4 b [[user(l1)]]; float4 c [[user(l2)]]; float4 d [[user(l3)]]; };
vertex VO8 vs8(uint v [[vertex_id]]) { VO8 o; o.p = float4(float(v & 1u), float(v >> 1), 0.0, 1.0); o.a = float4(float(v)); o.b = o.a*2.0; o.c = o.a*3.0; o.d = o.a*4.0; return o; }
fragment float4 fm8(VO8 u [[stage_in]], constant float4 &c [[buffer(0)]]) { return (u.a * c + u.b * u.c) * (u.d + c.wzyx) - u.a*u.d; }
fragment float4 fm8b(VO8 u [[stage_in]], constant float4 &c [[buffer(0)]]) { return float4(u.a.x*u.b.y + u.c.z, u.d.x*c.y, u.a.w+u.b.w+u.c.w+u.d.w, u.d.y*u.a.z); }
fragment M2 m2v(VO u [[stage_in]], constant float4 &c [[buffer(0)]]) { M2 o; o.a = u.u * c; o.b = u.u + c; return o; }
fragment M4 m4v(VO u [[stage_in]], constant float4 &c [[buffer(0)]]) { M4 o; o.a = u.u * c; o.b = u.u + c; o.c = u.u - c; o.d = u.u * 0.5 + c; return o; }
