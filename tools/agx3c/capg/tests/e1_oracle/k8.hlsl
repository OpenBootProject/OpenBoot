Texture2D<float4> t0 : register(t0); Texture2D<float4> t1 : register(t1); RWStructuredBuffer<float> o : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { o[id.y*4+id.x] = t1.Load(int3(id.xy,0)).x + t0.Load(int3(id.xy,0)).y; }
