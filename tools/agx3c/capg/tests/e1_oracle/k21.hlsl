RWTexture2D<uint> w : register(u0); RWStructuredBuffer<uint> o : register(u1);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { o[id.y*4+id.x] = w[id.xy]; }
