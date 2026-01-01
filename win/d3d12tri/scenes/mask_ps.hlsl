// d3d12scenes dwm_mask (D3D11-PATH D.25): DWM-like composition: the content texture t0 / s0 times a mask texture t1 / s1 (its green channel) and the vertex alpha, premultiplied.
Texture2D<float4> content : register(t0);
Texture2D<float4> mask : register(t1);
SamplerState sc : register(s0);
SamplerState sm : register(s1);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { float4 c = content.Sample(sc, uv); float m = mask.Sample(sm, uv).g * col.a; return float4(c.rgb * m, m); }
