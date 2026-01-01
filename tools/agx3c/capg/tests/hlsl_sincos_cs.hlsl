StructuredBuffer<float> a : register(t0);
RWStructuredBuffer<float> o : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) { o[id.x] = sin(a[id.x]); o[id.x + 64] = cos(a[id.x]); }
