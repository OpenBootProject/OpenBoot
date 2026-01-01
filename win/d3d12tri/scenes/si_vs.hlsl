// d3d12scenes: scene vfmt_sint16 (D3D11-PATH D.14): POSITION R16G16_SINT (thousandths of the clip range) and COLOR R8G8B8A8_UINT (0..255), the integer vertex fetch forms of the G17X oracle.
struct VSIn  { int2 pos : POSITION; uint4 col : COLOR0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = float4(float2(i.pos) * 0.001, 0.5, 1.0); o.col = float4(i.col) / 255.0; return o; }
