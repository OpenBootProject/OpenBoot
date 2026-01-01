// d3d12scenes ps2tex (CAPTURE-G-COMPILER.md section 13): two textures with two samplers at the plain varying, averaged (the general pixel texture path: t0 / s0 and t1 / s1 by register).
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
SamplerState s0 : register(s0);
SamplerState s1 : register(s1);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return (t0.Sample(s0, uv) + t1.Sample(s1, uv)) * 0.5 * col; }
