struct PSIn { float4 pos : SV_Position; float4 sm : COLOR0; nointerpolation float4 fl : COLOR1; nointerpolation uint id : TEXCOORD0; };
float4 main(PSIn i) : SV_Target { return float4(float(i.id) / 255.0f, i.fl.y, i.sm.z, 1.0f); }
