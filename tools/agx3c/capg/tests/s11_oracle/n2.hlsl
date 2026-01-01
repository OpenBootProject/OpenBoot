RWStructuredBuffer<uint> o : register(u0); StructuredBuffer<uint> a : register(t0);
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) { uint n = a[id.x]; uint m = a[id.x+64];
 [loop] for (uint i = 0; i < n; i++) { [loop] for (uint j = 0; j < m; j++) o[id.x*64 + i*8 + j] = i + j; } }
