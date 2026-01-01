#include <metal_stdlib>
using namespace metal;
struct VI { uint2 a [[attribute(0)]]; };
struct VO { float4 p [[position]]; float4 c [[user(locn0)]]; };
vertex VO vs(VI i [[stage_in]]) { VO o; o.p = float4(0.0, 0.0, 0.0, 1.0); o.c = float4(as_type<float>(i.a.x), as_type<float>(i.a.y), 0.0, 1.0); return o; }
fragment float4 fs(VO i [[stage_in]]) { return i.c; }
