Texture2D<float4> t0 : register(t0);
SamplerState s0 : register(s0);
cbuffer C : register(b0) { float4 k; };
struct VI { float4 p : POSITION; float2 uv : TEXCOORD0; };
struct VO { float4 pos : SV_Position; float4 c : TEXCOORD0; };
VO main(VI i, uint iid : SV_InstanceID) {
  VO o; o.pos = i.p + k * iid; o.c = t0.SampleLevel(s0, i.uv, 2); return o; }
