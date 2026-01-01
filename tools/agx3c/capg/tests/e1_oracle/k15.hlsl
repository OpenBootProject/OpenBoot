Texture2D<uint4> t : register(t0); RWStructuredBuffer<uint4> o : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { o[id.y*4+id.x] = t.Load(int3(id.xy,0)); }
