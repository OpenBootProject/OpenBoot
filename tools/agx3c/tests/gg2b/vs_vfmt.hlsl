// GG2B B.3: one input per added vertex fetch format (R8_UNORM .. R10G10B10A2_UINT); the format of each attribute is the agx3c key's (--vattr)
struct I { float a0 : TEXCOORD0; float a1 : TEXCOORD1; uint a2 : TEXCOORD2; int a3 : TEXCOORD3; float2 a4 : TEXCOORD4; int2 a5 : TEXCOORD5; float a6 : TEXCOORD6; float a7 : TEXCOORD7; float3 a8 : TEXCOORD8; uint4 a9 : TEXCOORD9; };
struct O { float4 pos : SV_Position; float4 c : TEXCOORD0; };
O main(I i) { O o; o.pos = float4(i.a0, i.a1, i.a6, i.a7); o.c = float4(i.a4, i.a8.xy) + i.a8.z + float4(i.a2, i.a3, i.a5.x + i.a5.y, i.a9.x + i.a9.y + i.a9.z + i.a9.w); return o; }
