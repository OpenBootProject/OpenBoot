RWTexture2D<uint4> w : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { w[id.xy] = uint4(id.x, id.y, id.x+id.y, 7); }
