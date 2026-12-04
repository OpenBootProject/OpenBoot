// d3d12scenes: diagnostic: the texture coordinate times the colour (no sampling): r = u * col.r, g = v * col.g, b = 0.5 * col.b, a = col.a
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return float4(uv.x, uv.y, 0.5, 1.0) * col; }
