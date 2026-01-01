// GG2B: pixel forms (probes/tex f_forms fs_impl): offset, min-LOD, bias + min-LOD, 3-D, comparison, constant array layer, register bias of texture 4
Texture2DArray<float4> ta : register(t0);
Texture3D<float4> t3 : register(t1);
Texture2D<float> ts : register(t3);
Texture2D<float4> t2 : register(t4);
SamplerState s : register(s0);
SamplerComparisonState sc : register(s1);
cbuffer P : register(b0) { float4 p; };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float3 d : TEXCOORD1) : SV_Target {
  float4 a = ta.Sample(s, float3(uv, 1));
  a += t3.Sample(s, d);
  a += ts.SampleCmp(sc, uv, p.x);
  a += t2.SampleBias(s, uv, p.y);
  a += t2.Sample(s, uv, int2(0, 0), p.z);
  a += t2.SampleBias(s, uv, p.y) * 0 + t2.Sample(s, uv, int2(-3, 2));
  return a;
}
// GGRETIRE3: the 1-D sample form (t1.Sample) is gone: ONED2D (retired) lowers every 1-D texture to the 2-D form, which has no pixel Sample oracle row
