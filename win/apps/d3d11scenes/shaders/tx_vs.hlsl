struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; };
VO main(float3 p : POSITION, float2 uv : TEXCOORD0) { VO o; o.p = float4(p, 1); o.uv = uv; return o; }
