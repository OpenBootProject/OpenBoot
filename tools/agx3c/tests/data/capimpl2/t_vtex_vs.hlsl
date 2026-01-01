Texture2D<float4> t0 : register(t0);
Texture2D<float4> t5 : register(t5);
SamplerState s0 : register(s0);
SamplerState s3 : register(s3);
struct VO { float4 pos : SV_Position; float4 c : TEXCOORD0; };
VO main(uint vid : SV_VertexID) {
  VO o; float2 uv = float2(vid & 1, vid >> 1);
  o.pos = float4(uv, 0, 1) + t0.SampleLevel(s0, uv, 0);
  o.c = t5.SampleLevel(s3, uv, 0) + t5.Load(int3(vid, 0, 0));
  return o; }
