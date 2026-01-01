Texture2DArray<float4> t : register(t0);
SamplerState s : register(s0);
StructuredBuffer<float4> b : register(t1);
RWStructuredBuffer<float4> o : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
  float4 p = b[id.x];
  float4 r = t.Load(int4(id.x & 7, id.x >> 3, id.y, 0));
  r += t.SampleLevel(s, p.xyz, 0);
  r += t.SampleLevel(s, p.xyz, p.w);
  r += t.SampleLevel(s, p.xyz, 2);
  o[id.x] = r;
}
