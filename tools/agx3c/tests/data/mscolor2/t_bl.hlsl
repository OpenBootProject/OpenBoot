cbuffer C : register(b0) { float4 c; };
float4 main() : SV_Target { return c; }
