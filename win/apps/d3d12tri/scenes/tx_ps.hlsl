// d3d12scenes: textured quad, pixel shader: texture t0 and sampler s0, times the interpolated colour.
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return tex.Sample(smp, uv) * col; }
