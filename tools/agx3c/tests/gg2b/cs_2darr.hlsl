// GG2B: compute forms of a 2-D array texture (probes/tex k_2darr): register lod + offset, gradient, Load, gather
Texture2DArray<float4> t : register(t0);
SamplerState s : register(s0);
RWStructuredBuffer<float4> o : register(u0);
cbuffer P : register(b0) { float4 p; };
[numthreads(8, 8, 1)]
void main(uint3 g : SV_DispatchThreadID) {
  float2 uv = float2(g.xy) * p.xy; uint L = (uint)p.w;
  o[0] = t.SampleLevel(s, float3(uv, L), p.z, int2(1, -2));
  o[1] = t.SampleGrad(s, float3(uv, L), float2(p.z, 0), float2(0, p.w));
  o[2] = t.Load(int4(g.xy, L, (int)p.z));
  o[3] = t.GatherRed(s, float3(uv, L));
}
