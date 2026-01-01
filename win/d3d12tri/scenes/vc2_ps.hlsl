// d3d12scenes: pixel shader that returns the interpolated vertex colour with red and blue swapped (the second pipeline of the two-PSO scenes).
float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target0 { return float4(col.b, col.g, col.r, col.a); }
