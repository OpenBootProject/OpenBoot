// d3d12scenes tex_flat / pso_churn (D3D11-PATH D.17): tx_vs with a FLAT colour output (DXIL packs a nointerpolation element apart: the pixel stage must see the same signature).
struct VSIn  { float4 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; nointerpolation float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.uv = i.uv; o.col = i.col; return o; }
