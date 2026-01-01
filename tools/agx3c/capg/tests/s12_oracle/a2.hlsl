struct V { float3 p; float4 c; float s; uint t; };
StructuredBuffer<V> src : register(t0);
RWStructuredBuffer<V> dst : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
  V v = src[id.x];
  v.c *= 2.0;
  dst[id.x] = v;
}
