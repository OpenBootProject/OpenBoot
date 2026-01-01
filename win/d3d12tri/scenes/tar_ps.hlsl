// d3d12scenes (INTEGRATION.md 100): textured quad through a Texture2DArray: slice 0 of the view (srv_slice: the view starts at slice 2 of a 4-slice texture), times the colour.
Texture2DArray<float4> tex : register(t0);
SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return tex.Sample(smp, float3(uv, 0.0f)) * col; }
