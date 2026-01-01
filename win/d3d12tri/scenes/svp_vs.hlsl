// d3d12scenes: vc_vs with the position read from a vertex input named SV_Position (LINES.md: DWM's pipelines, agx-int-122 "vertex input SV_POSITION: system value 1 is not supported").
// A vertex-shader INPUT called SV_Position is an ordinary attribute fetched from the layout element of that name.
struct VSIn  { float4 pos : SV_Position; float4 col : COLOR0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.col = i.col; return o; }
