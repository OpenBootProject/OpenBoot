cbuffer Transform : register(b0) { float4x4 mvp; float4 tint; };
struct VSIn  { float3 pos : POSITION; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = mul(mvp, float4(i.pos, 1.0)); o.uv = i.uv; o.col = tint; return o; }
