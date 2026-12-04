// d3d12scenes bind_mix (D3D11-PATH D.25): one texture at t3 with the sampler s2 at the plain varying (the template path, the program naming another register than t0 / s0), times the colour.
Texture2D<float4> t3 : register(t3);
SamplerState s2 : register(s2);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return t3.Sample(s2, uv) * col; }
