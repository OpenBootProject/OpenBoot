cbuffer C : register(b0) { float4 c; };
float4 main() : SV_Target { if (c.w < 0.5) discard; return c; }
