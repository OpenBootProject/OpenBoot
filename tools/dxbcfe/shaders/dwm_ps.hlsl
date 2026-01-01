// DWM-like composition pixel shader: sample, modulate by opacity, premultiply
cbuffer Frame : register(b0) { float4 tint; float opacity; };
Texture2D<float4> tex : register(t0);
SamplerState smp : register(s0);
struct PI { float4 pos : SV_Position; float4 col : COLOR; float2 uv : TEXCOORD0; };
float4 main(PI i) : SV_Target { float4 c = tex.Sample(smp, i.uv) * i.col * opacity; c.rgb *= c.a; return c; }
