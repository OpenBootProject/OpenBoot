// integer / array / buffer textures (ANGLE copy and WebGL2 shapes), written for this probe
Texture2D<uint4> TU : register(t0);
Texture2D<int4> TI : register(t0);
Texture2DArray<float4> TA : register(t0);
Buffer<float4> TB : register(t0);
SamplerState S : register(s0);
cbuffer C : register(b0) { int layer; int offs; };
uint4 ps_loadu(in float4 pos : SV_POSITION) : SV_Target0 { return TU.Load(int3(pos.xy, 0)); }
int4 ps_loadi(in float4 pos : SV_POSITION) : SV_Target0 { return TI.Load(int3(pos.xy, 0)); }
float4 ps_loadu_f(in float4 pos : SV_POSITION) : SV_Target0 { return float4(TU.Load(int3(pos.xy, 0))) / 255.0; }
float4 ps_array(in float4 pos : SV_POSITION, in float3 uvw : TEXCOORD0) : SV_Target0 { return TA.Sample(S, uvw); }
float4 ps_arraycb(in float4 pos : SV_POSITION, in float2 uv : TEXCOORD0) : SV_Target0 { return TA.SampleLevel(S, float3(uv, layer), 0); }
float4 ps_arrayld(in float4 pos : SV_POSITION) : SV_Target0 { return TA.Load(int4(pos.xy, layer, 0)); }
float4 ps_buffer(in float4 pos : SV_POSITION) : SV_Target0 { int x = int(pos.x) + int(pos.y) * 64 + offs; return TB.Load(x); }
