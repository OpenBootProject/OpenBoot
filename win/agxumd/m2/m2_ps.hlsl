// M2 pixel shader: solid colour (the vertex colour is the same on all three vertices); same body as tools/agxdxil/hlsl/tri_ps.hlsl.
float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target0 { return col.bgra; }
