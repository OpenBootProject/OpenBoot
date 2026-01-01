// d3d12scenes zout (CAPTURE-G-COMPILER 19): SV_Depth from the vertex colour's alpha (the op622 depth frame); the colour is rgb with alpha 1
struct PSOut { float4 c : SV_Target0; float d : SV_Depth; };
PSOut main(float4 pos : SV_Position, float4 col : COLOR0) { PSOut o; o.c = float4(col.rgb, 1.0); o.d = col.a; return o; }
