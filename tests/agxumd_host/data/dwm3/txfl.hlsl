// D3D11-PATH.md D.17 host fixtures (dxc 1.9 SM6.0 -Od, containers): the template-textured class with flat / noperspective inputs, and a vertex input with no layout element
struct VI { float4 pos : POSITION; float4 col : COLOR; float2 uv : TEXCOORD; };
struct VOF { float4 pos : SV_Position; float2 uv : TEXCOORD0; nointerpolation float4 tint : COLOR0; };
VOF vs_fl(VI i) { VOF o; o.pos = i.pos; o.uv = i.uv; o.tint = i.col; return o; }
Texture2D t : register(t0); SamplerState s : register(s0);
float4 ps_fl(VOF i) : SV_Target { return t.Sample(s, i.uv) * i.tint; }
struct VON { float4 pos : SV_Position; float2 uv : TEXCOORD0; noperspective float2 np : TEXCOORD1; };
VON vs_np(VI i) { VON o; o.pos = i.pos; o.uv = i.uv; o.np = i.col.xy; return o; }
float4 ps_np(VON i) : SV_Target { return t.Sample(s, i.uv) * float4(i.np, 1, 1); }
struct VOC { float4 pos : SV_Position; float4 col : COLOR0; };
VOC vs_miss(VI i) { VOC o; o.pos = i.pos; o.col = i.col; return o; }
float4 ps_col(VOC i) : SV_Target { return i.col; }
