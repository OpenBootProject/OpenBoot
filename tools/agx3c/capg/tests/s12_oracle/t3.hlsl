Buffer<float4> tb : register(t0);
Buffer<uint> ub : register(t1);
RWBuffer<float4> rb : register(u0);
RWBuffer<uint> rc : register(u1);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
  float4 v = tb.Load(id.x) + tb[id.x + 3];
  uint k = ub[id.x];
  rb[id.x] = v * rb[id.x + 64];
  rc[id.x] = k + rc[id.x];
}
