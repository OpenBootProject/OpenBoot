struct VO { float4 p : SV_Position; float4 c : COLOR0; };
VO main(float3 p : POSITION, float4 c : COLOR0) { VO o; o.p = float4(p, 1); o.c = c; return o; }
