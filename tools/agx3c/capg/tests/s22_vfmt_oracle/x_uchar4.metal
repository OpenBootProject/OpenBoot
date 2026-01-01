#include <metal_stdlib>
using namespace metal;
struct VI { uint4 a [[attribute(0)]]; };
struct VO { float4 p [[position]]; float4 c [[user(locn0)]]; };
vertex VO vs(VI i [[stage_in]]) { VO o; o.p = float4(0.0, 0.0, 0.0, 1.0); o.c = as_type<float4>(i.a * uint4(3, 5, 7, 9)); return o; }
fragment float4 fs(VO i [[stage_in]]) { return i.c; }
