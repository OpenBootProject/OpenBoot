// GG2B: compute comparison forms (probes/tex k_shadow): SampleCmpLevelZero, + offset, array, GatherCmp
Texture2D<float> t : register(t0);
Texture2DArray<float> ta : register(t1);
SamplerComparisonState s : register(s0);
RWStructuredBuffer<float4> o : register(u0);
cbuffer P : register(b0) { float4 p; };
[numthreads(8, 8, 1)]
void main(uint3 g : SV_DispatchThreadID) {
  float2 uv = float2(g.xy) * p.xy;
  o[0] = t.SampleCmpLevelZero(s, uv, p.z);
  o[1] = t.SampleCmpLevelZero(s, uv, p.z, int2(1, -1));
  o[2] = ta.SampleCmpLevelZero(s, float3(uv, (uint)p.w), p.z);
  o[3] = t.GatherCmp(s, uv, p.z);
}
