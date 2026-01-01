// d3d12scenes: vertex shader of the vertex-buffer scenes: position and colour straight from the vertex buffer (POSITION float4, COLOR float4).
struct VSIn  { float4 pos : POSITION; float4 col : COLOR0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.col = i.col; return o; }
