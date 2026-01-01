// d3d12scenes: diagnostic: red = the sample's alpha, green = the interpolated colour's alpha, blue = the interpolated colour's red (all 1 for the solid texture and white vertices)
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { float4 t = tex.Sample(smp, uv); return float4(t.a, col.a, col.r * col.g * col.b, 1.0); }
