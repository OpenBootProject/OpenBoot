// Edge / ANGLE-shaped shader clears (written for this probe, in the shape of ANGLE's Clear11 pixel shaders): colour from a constant buffer, depth from the same buffer.
cbuffer ColorAndDepth : register(b0) { float4 color_Float; uint4 color_Uint; int4 color_Sint; float zDepth; };
struct PS_F1 { float4 c0 : SV_Target0; float depth : SV_Depth; };
PS_F1 ps_clear_f1(in float4 pos : SV_POSITION) { PS_F1 o; o.c0 = color_Float; o.depth = zDepth; return o; }
struct PS_F4 { float4 c0 : SV_Target0; float4 c1 : SV_Target1; float4 c2 : SV_Target2; float4 c3 : SV_Target3; float depth : SV_Depth; };
PS_F4 ps_clear_f4(in float4 pos : SV_POSITION) { PS_F4 o; o.c0 = color_Float; o.c1 = color_Float; o.c2 = color_Float; o.c3 = color_Float; o.depth = zDepth; return o; }
struct PS_F8 { float4 c0 : SV_Target0; float4 c1 : SV_Target1; float4 c2 : SV_Target2; float4 c3 : SV_Target3; float4 c4 : SV_Target4; float4 c5 : SV_Target5; float4 c6 : SV_Target6; float4 c7 : SV_Target7; float depth : SV_Depth; };
PS_F8 ps_clear_f8(in float4 pos : SV_POSITION) { PS_F8 o; o.c0 = color_Float; o.c1 = color_Float; o.c2 = color_Float; o.c3 = color_Float; o.c4 = color_Float; o.c5 = color_Float; o.c6 = color_Float; o.c7 = color_Float; o.depth = zDepth; return o; }
struct PS_U1 { uint4 c0 : SV_Target0; float depth : SV_Depth; };
PS_U1 ps_clear_u1(in float4 pos : SV_POSITION) { PS_U1 o; o.c0 = color_Uint; o.depth = zDepth; return o; }
struct PS_I1 { int4 c0 : SV_Target0; float depth : SV_Depth; };
PS_I1 ps_clear_i1(in float4 pos : SV_POSITION) { PS_I1 o; o.c0 = color_Sint; o.depth = zDepth; return o; }
float ps_clear_depth(in float4 pos : SV_POSITION) : SV_Depth { return zDepth; }
