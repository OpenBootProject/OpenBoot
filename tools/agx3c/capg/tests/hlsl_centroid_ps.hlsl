struct PSIn { float4 pos : SV_Position; centroid float4 cp : COLOR0; float2 sm : TEXCOORD0; };
float4 main(PSIn i) : SV_Target { return float4(i.cp.x, i.cp.y, i.sm.x, i.sm.y); }
