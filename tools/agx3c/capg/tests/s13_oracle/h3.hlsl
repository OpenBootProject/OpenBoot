// section 13: two array textures loaded: two sets of hidden words?
Texture2DArray<float4> t : register(t0);
Texture2DArray<float4> u : register(t1);
RWStructuredBuffer<float4> o : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) { o[id.x] = t.Load(int4(id.x & 7, id.x >> 3, id.y, 0)) + u.Load(int4(id.x & 3, id.x >> 2, id.y + 1, 0)); }
