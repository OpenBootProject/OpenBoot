// d3d12scenes tex_nopersp (D3D11-PATH D.17): tx_vs with a NOPERSPECTIVE colour output.
struct VSIn  { float4 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; noperspective float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.uv = i.uv; o.col = i.col; return o; }
