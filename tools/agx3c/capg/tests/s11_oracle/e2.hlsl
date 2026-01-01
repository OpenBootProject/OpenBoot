RWStructuredBuffer<uint> o : register(u0); StructuredBuffer<uint> a : register(t0);
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) { uint x = a[id.x]; uint v = 5;
 if (x > 3) { if (x > 7) { o[id.x] = 1; v = a[x]; } else { o[id.x+64] = 2; v = a[x+1]; } } o[id.x+128] = v; }
