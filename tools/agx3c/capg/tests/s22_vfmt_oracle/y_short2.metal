#include <metal_stdlib>
using namespace metal;
struct VI { int2 a [[attribute(0)]]; };
struct VO { float4 p [[position]]; float4 c [[user(locn0)]]; };
vertex VO vs(VI i [[stage_in]], constant int *k [[buffer(0)]]) { VO o; o.p = float4(0.0, 0.0, 0.0, 1.0); int s = i.a.x, t = i.a.y; o.c = as_type<float4>(int4(k[s], k[t], s / t, 0)); return o; }
fragment float4 fs(VO i [[stage_in]]) { return i.c; }
