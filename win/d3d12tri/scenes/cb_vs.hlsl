// d3d12scenes: vertex shader with a root constant buffer b0: the vertex colour times the tint (no pixel-shader buffer access: the compiler has no captured fragment program that reads a buffer).
cbuffer C : register(b0) { float4 tint; };
struct VSIn  { float4 pos : POSITION; float4 col : COLOR0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.col = i.col * tint; return o; }
