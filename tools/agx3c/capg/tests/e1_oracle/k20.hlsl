RWTexture2D<int4> w : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { w[id.xy] = int4(id.x, -1, 3, 7); }
