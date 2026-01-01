// d3d12scenes: scenes flat / flat_pv, vertex shader: POSITION float3, COLOR float4 (smooth), TEXCOORD0 float4 (flat tint), TEXCOORD1 float (flat scalar).
struct VSIn  { float3 pos : POSITION; float4 col : COLOR0; float4 tint : TEXCOORD0; float k : TEXCOORD1; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; nointerpolation float4 tint : TEXCOORD0; nointerpolation float k : TEXCOORD1; };
VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 1.0); o.col = i.col; o.tint = i.tint; o.k = i.k; return o; }
