// d3d12scenes samp_bias (CAPTURE-G-COMPILER 19): SampleBias with a constant bias (op15677 #0x21e884) and a register bias from the vertex alpha (op15693)
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return 0.5 * tex.SampleBias(smp, uv, -0.5) + 0.5 * tex.SampleBias(smp, uv, col.a); }
