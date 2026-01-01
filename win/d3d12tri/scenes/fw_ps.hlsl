// d3d12scenes deriv_fwidth (CAPTURE-G-COMPILER 19): fwidth / ddx / ddy of a linear texture coordinate (op1100 / op1132); constant over the quad
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return float4(fwidth(uv.x) * 16.0, abs(ddy(uv.y)) * 32.0, abs(ddx(uv.y)) * 32.0 + 0.25, 1.0); }
