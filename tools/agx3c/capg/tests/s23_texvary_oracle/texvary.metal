#include <metal_stdlib>
using namespace metal;
struct VIn { float4 pos [[attribute(0)]]; float4 col [[attribute(1)]]; float2 uv [[attribute(2)]]; };
struct VOutF { float4 pos [[position]]; float2 uv [[user(locn0)]]; float4 tint [[flat]] [[user(locn1)]]; };
struct VOutN { float4 pos [[position]]; float2 uv [[user(locn0)]]; float2 np [[center_no_perspective]] [[user(locn1)]]; };
struct VOutM { float4 pos [[position]]; float2 uv [[user(locn0)]]; float4 col [[user(locn1)]]; float4 tint [[flat]] [[user(locn2)]]; float2 np [[center_no_perspective]] [[user(locn3)]]; };
vertex VOutF vs_f(VIn i [[stage_in]]) { VOutF o; o.pos = i.pos; o.uv = i.uv; o.tint = i.col; return o; }
fragment float4 fs_f(VOutF i [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, i.uv) * i.tint; }
vertex VOutN vs_n(VIn i [[stage_in]]) { VOutN o; o.pos = i.pos; o.uv = i.uv; o.np = i.col.xy; return o; }
fragment float4 fs_n(VOutN i [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, i.uv) * float4(i.np, 1, 1); }
vertex VOutM vs_m(VIn i [[stage_in]]) { VOutM o; o.pos = i.pos; o.uv = i.uv; o.col = i.col; o.tint = i.col.wzyx; o.np = i.col.xy; return o; }
fragment float4 fs_m(VOutM i [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, i.uv) * i.col * i.tint + float4(i.np, 0, 0); }
