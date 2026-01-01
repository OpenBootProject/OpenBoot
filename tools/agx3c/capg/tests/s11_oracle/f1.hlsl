RWStructuredBuffer<uint> o : register(u0); StructuredBuffer<uint> a : register(t0);
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) { o[id.x] = firstbithigh(a[id.x]); }
