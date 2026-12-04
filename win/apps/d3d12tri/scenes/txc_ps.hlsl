// d3d12scenes pscomputedcoord (section 13): one texture sampled at a coordinate the shader computes (the transposed varying, mirrored and scaled), not the plain varying of the template.
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return tex.Sample(smp, float2(1.0 - uv.y, uv.x) * 0.75 + 0.125) * col; }
