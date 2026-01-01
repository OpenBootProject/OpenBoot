cbuffer C : register(b0) { float4 c; };
struct O { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; float4 d : SV_Target3; };
O main() { O o; o.a = c; o.b = c * 2.0; o.c = c * 3.0; o.d = c * 4.0; return o; }
