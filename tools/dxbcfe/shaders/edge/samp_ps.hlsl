// SampleBias / SampleGrad, written for this probe
Texture2D<float4> T : register(t0);
SamplerState S : register(s0);
cbuffer C : register(b0) { float bias; };
float4 ps_bias(in float4 pos : SV_POSITION, in float2 uv : TEXCOORD0) : SV_Target0 { return T.SampleBias(S, uv, -0.5); }
float4 ps_biascb(in float4 pos : SV_POSITION, in float2 uv : TEXCOORD0) : SV_Target0 { return T.SampleBias(S, uv, bias); }
float4 ps_grad(in float4 pos : SV_POSITION, in float2 uv : TEXCOORD0) : SV_Target0 { return T.SampleGrad(S, uv, ddx(uv) * 2.0, ddy(uv) * 2.0); }
float4 ps_gradk(in float4 pos : SV_POSITION, in float2 uv : TEXCOORD0) : SV_Target0 { return T.SampleGrad(S, uv, float2(0.01, 0), float2(0, 0.01)); }
