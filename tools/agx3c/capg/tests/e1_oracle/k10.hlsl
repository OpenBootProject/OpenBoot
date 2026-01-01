Texture2D<float4> t : register(t0); RWStructuredBuffer<float> o : register(u0); RWStructuredBuffer<float> o2 : register(u1);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { o[id.y*4+id.x] = t.Load(int3(id.xy,0)).x; o2[id.x] = 1.0; }
