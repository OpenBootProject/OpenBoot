// d3d12scenes p9_bx_vk (P9HANG.md round 6): p9_kx8's input assembler (POSITION float4, COLOR float4, TEXCOORD0 float2, stride 48: tx_vs' layout, 10 fetched components) feeding
// dwm's pass-9 pixel interface (TEXCOORD1 = (uv, 0, 0), TEXCOORD2 = (uv, col.zw)): the same varying values dwm's own VS exports for p9_dwm's vertices, from kx8's vertex form.
struct VSIn  { float4 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 a : TEXCOORD1; float4 b : TEXCOORD2; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.a = float4(i.uv, 0.0f, 0.0f); o.b = float4(i.uv, i.col.zw); return o; }
