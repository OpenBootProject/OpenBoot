#include <metal_stdlib>
using namespace metal;
struct VO { float4 p [[position]]; float4 u [[user(l0)]]; };
vertex VO vs(uint v [[vertex_id]]) { VO o; o.p = float4(float(v & 1u), float(v >> 1), 0.0, 1.0); o.u = float4(float(v)); return o; }
fragment float4 f4(constant float4 &c [[buffer(0)]]) { return c; }
fragment float2 f2(constant float4 &c [[buffer(0)]]) { return c.xy; }
fragment float f1(constant float4 &c [[buffer(0)]]) { return c.x; }
fragment half4 h4(constant half4 &c [[buffer(0)]]) { return c; }
struct M2 { float4 a [[color(0)]]; float4 b [[color(1)]]; };
fragment M2 m2(constant float4 &c [[buffer(0)]]) { M2 o; o.a = c; o.b = c * 2.0; return o; }
fragment float4 interp(VO u [[stage_in]], constant float4 &c [[buffer(0)]]) { return u.u * c; }
