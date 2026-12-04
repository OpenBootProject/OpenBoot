cbuffer Xf : register(b0) { float4 scale_off; float4 tint; };
struct VO { float4 p : SV_Position; float4 c : COLOR0; };
VO main(float3 p : POSITION, float4 c : COLOR0) { VO o; o.p = float4(p.xy * scale_off.xy + scale_off.zw, p.z, 1); o.c = c * tint; return o; }
