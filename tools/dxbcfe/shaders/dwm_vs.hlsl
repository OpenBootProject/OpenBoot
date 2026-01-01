// DWM-like composition vertex shader: transform + pass uv/colour
cbuffer Frame : register(b0) { float4x4 wvp; float4 tint; };
struct VI { float4 pos : POSITION; float4 col : COLOR; float2 uv : TEXCOORD0; };
struct VO { float4 pos : SV_Position; float4 col : COLOR; float2 uv : TEXCOORD0; };
VO main(VI i) { VO o; o.pos = mul(wvp, float4(i.pos.xyz, 1)); o.col = i.col * tint; o.uv = i.uv; return o; }
