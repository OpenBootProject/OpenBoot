cbuffer c : register(b0) { float4 v0; float4 v1; float4 v2; float4 v3; float4 v4; float4 v5; };
struct O { float4 c0 : SV_Target0; float4 c1 : SV_Target1; float4 c2 : SV_Target2; float4 c3 : SV_Target3; float4 c4 : SV_Target4; float4 c5 : SV_Target5; };
O main() { O o; o.c0 = v0; o.c1 = v1; o.c2 = v2; o.c3 = v3; o.c4 = v4; o.c5 = v5; return o; }
