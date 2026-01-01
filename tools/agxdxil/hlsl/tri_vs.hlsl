struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(float4 pos : POSITION, float4 col : COLOR0) { VSOut o; o.pos = float4(pos.xy * pos.z, pos.z, pos.w); o.col = col; return o; }
