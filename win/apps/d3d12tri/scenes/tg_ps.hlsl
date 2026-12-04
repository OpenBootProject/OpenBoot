// d3d12scenes samp_grad (CAPTURE-G-COMPILER 19): SampleGrad with the shader's own derivatives (op15677 #0x21ea84, the U0/32 window)
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return tex.SampleGrad(smp, uv, ddx(uv), ddy(uv)) * col; }
