// d3d12scenes: pixel shader with a root constant buffer b0 (scene pscbv): the interpolated vertex colour times the tint.  The vertex shader is the plain vertex-colour one (vc_vs): the only buffer read
// is the pixel stage's.  No capture of a pixel program reading a buffer exists (settled by the macOS capture g_c_fsbuf); this scene is the hardware test of the design.
cbuffer C : register(b0) { float4 tint; };
float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target0 { return col * tint; }
