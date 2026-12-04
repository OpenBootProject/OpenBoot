Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return tex.Sample(smp, uv) * float4(1.0, 1.0, 1.0, 0.5); }
