// D3D11-PATH D.27: dxc -T ps_6_2 -E main -denorm ftz fcanon_ps.hlsl -Fo fcanon_ps.cso.  Under the flush-to-zero float mode NIR rewrites -(-x) and max(y, y) used as integers into fcanonicalize
// (nir_opt_algebraic optimize_fcanonicalize); agx3c refused it before D.27 (DWM, INTEGRATION.md 104).
Texture2D<float4> tex : register(t0); SamplerState smp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { float4 t = tex.Sample(smp, uv); uint u = asuint(-(-t.x)) ^ asuint(max(t.y, t.y)); return float4(asfloat(u & 0x3f800000u), t.yzw); }
