Texture2D t : register(t0); SamplerState s : register(s0);
struct PF { float4 pos : SV_Position; float2 uv : TEXCOORD0; nointerpolation float4 tint : COLOR0; };
float4 ps_f(PF i) : SV_Target { return t.Sample(s, i.uv) * i.tint; }
struct PN { float4 pos : SV_Position; float2 uv : TEXCOORD0; noperspective float2 np : TEXCOORD1; };
float4 ps_n(PN i) : SV_Target { return t.Sample(s, i.uv) * float4(i.np, 1, 1); }
struct PM { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; nointerpolation float4 tint : COLOR1; noperspective float2 np : TEXCOORD1; };
float4 ps_m(PM i) : SV_Target { return t.Sample(s, i.uv) * i.col * i.tint + float4(i.np, 0, 0); }
