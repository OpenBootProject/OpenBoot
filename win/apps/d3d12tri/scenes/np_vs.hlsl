// d3d12scenes: scene nopersp, vertex shader: POSITION float4 (w differs per vertex), COLOR float4 (smooth), TEXCOORD0 float2 (noperspective).
struct VSIn  { float4 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; noperspective float2 uv : TEXCOORD0; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.col = i.col; o.uv = i.uv; return o; }
