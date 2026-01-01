cbuffer C : register(b0) { float4 c; };
struct O { float4 a : SV_Target0; float d : SV_Depth; };
O main() { O o; o.a = c; o.d = c.z; return o; }
