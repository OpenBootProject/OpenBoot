// one interpolated varying times a constant: the shape of the oracle's `interp` case
cbuffer cb : register(b0) { float4 color; };
float4 main(float4 pos : SV_Position, float4 u : TEXCOORD0) : SV_Target { return u * color; }
