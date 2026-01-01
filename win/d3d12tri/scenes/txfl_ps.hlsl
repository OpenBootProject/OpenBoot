// d3d12scenes tex_flat / pso_churn (D3D11-PATH D.17): texture t0 at the template coordinate times a FLAT colour (the fs_tex class with a flat input: 098 DWM's refused shape).
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, nointerpolation float4 col : COLOR0) : SV_Target0 { return tex.Sample(smp, uv) * col; }
