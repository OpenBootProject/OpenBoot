// d3d12scenes: textured quad, vertex shader: POSITION float4, COLOR float4, TEXCOORD float2; outputs uv and colour (the varying set of the textured class: base COL_UV).
struct VSIn  { float4 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.uv = i.uv; o.col = i.col; return o; }
