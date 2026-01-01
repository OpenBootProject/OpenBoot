RWStructuredBuffer<uint> o : register(u0); StructuredBuffer<uint> a : register(t0);
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) { uint n = a[id.x]; uint m = a[id.x+64]; uint s = 0;
 for (uint i = 0; i < n; i++) for (uint j = 0; j < m; j++) s += i * j + 1;
 o[id.x] = s; }
