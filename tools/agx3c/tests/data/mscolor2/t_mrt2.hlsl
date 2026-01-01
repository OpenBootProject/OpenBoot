cbuffer C : register(b0) { float4 c; };
struct O { float4 a : SV_Target0; float4 b : SV_Target1; };
O main() { O o; o.a = c; o.b = c * 2.0; return o; }
