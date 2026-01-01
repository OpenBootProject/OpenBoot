// GG2B: compute forms of a 3-D texture (probes/tex k_3d): register lod, lod + offset, Load at a mip
Texture3D<float4> t : register(t0);
SamplerState s : register(s0);
RWStructuredBuffer<float4> o : register(u0);
cbuffer P : register(b0) { float4 p; };
[numthreads(4, 4, 4)]
void main(uint3 g : SV_DispatchThreadID) {
  float3 uvw = float3(g) * p.xyz;
  o[0] = t.SampleLevel(s, uvw, p.w);
  o[1] = t.SampleLevel(s, uvw, p.w, int3(1, -2, 3));
  o[3] = t.SampleGrad(s, uvw, float3(p.w, 0, 0), float3(0, p.w, 0));
  o[2] = t.Load(int4(g, (int)p.w));
}
