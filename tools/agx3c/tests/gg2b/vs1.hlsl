float4 main(float a : TEXCOORD0) : SV_Position { return float4(a, a * 2.0, a + 1.0, 1.0); }
