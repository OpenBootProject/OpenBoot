// d3d12scenes vmiss (D3D11-PATH D.17): the checker times (0.5 + colour); the colour comes from a vertex input the layout has no element for (reads 0 in x y z), so the picture is the checker at half brightness.
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return float4(tex.Sample(smp, uv).rgb * (0.5 + col.rgb), 1.0); }
