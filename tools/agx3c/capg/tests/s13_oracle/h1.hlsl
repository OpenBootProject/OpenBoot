// section 13: Load of a 2-D array texture, one output buffer: where do the hidden layer-clamp words live?
Texture2DArray<float4> t : register(t0);
RWStructuredBuffer<float4> o : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) { o[id.x] = t.Load(int4(id.x & 7, id.x >> 3, id.y, 0)); }
