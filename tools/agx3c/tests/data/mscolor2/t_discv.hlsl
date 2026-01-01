cbuffer C : register(b0) { float4 c; };
float4 main(float4 pos : SV_Position, float4 u : TEXCOORD0) : SV_Target { if (u.x < c.w) discard; return c; }
