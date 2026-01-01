// d3d12scenes: scene vary4, vertex shader: five attributes (POSITION float3, COLOR float4, TEXCOORD0 float2, NORMAL float3, TEXCOORD1 float), four varyings (colour, uv, normal, a scalar).
struct VSIn  { float3 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; float3 nrm : NORMAL0; float k : TEXCOORD1; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; float2 uv : TEXCOORD0; float3 nrm : NORMAL0; float k : TEXCOORD1; };
VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 1.0); o.col = i.col; o.uv = i.uv; o.nrm = i.nrm; o.k = i.k; return o; }
