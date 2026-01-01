// GG2B: compute Load forms: 1-D (level 0), multisampled (probes/tex k_1d, k_ms)
Texture1D<float4> t1 : register(t0);
Texture2DMS<float4> tm : register(t1);
RWStructuredBuffer<float4> o : register(u0);
cbuffer P : register(b0) { float4 p; };
[numthreads(8, 8, 1)]
void main(uint3 g : SV_DispatchThreadID) {
  o[0] = t1.Load(int2(g.x, 0));
  o[1] = tm.Load(int2(g.xy), (int)p.w);
}
