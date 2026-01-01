// section 13: as h1 with three more buffers in front of the texture use (do the hidden words follow the buffer slots?)
Texture2DArray<float4> t : register(t0);
StructuredBuffer<uint> a : register(t1);
StructuredBuffer<uint> b : register(t2);
RWStructuredBuffer<float4> o : register(u0);
RWStructuredBuffer<uint> o2 : register(u1);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) { o[id.x] = t.Load(int4(id.x & 7, id.x >> 3, a[id.y], 0)); o2[id.x] = b[id.x]; }
