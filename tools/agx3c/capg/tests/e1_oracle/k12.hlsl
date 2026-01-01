RWTexture2D<uint> w : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { w[id.xy] = id.x + id.y; }
