#include <metal_stdlib>
using namespace metal;
struct VI { float4 a [[attribute(0)]]; };
struct VO { float4 p [[position]]; float4 c [[user(locn0)]]; };
vertex VO vs(VI i [[stage_in]]) { VO o; o.p = float4(0.0, 0.0, 0.0, 1.0); o.c = i.a; return o; }
fragment float4 fs(VO i [[stage_in]]) { return i.c; }
