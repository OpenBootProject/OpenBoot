// GG2B3: compute forms of a cube texture (probes/tex k_cube): SampleLevel with a register lod, Gather (red)
TextureCube<float4> t : register(t0);
SamplerState s : register(s0);
RWStructuredBuffer<float4> o : register(u0);
cbuffer P : register(b0) { float4 p; };
[numthreads(8, 8, 1)]
void main(uint3 g : SV_DispatchThreadID) {
  float3 d = float3(float2(g.xy) * p.xy, p.z);
  o[0] = t.SampleLevel(s, d, p.w);
  o[2] = t.GatherRed(s, d);
}
