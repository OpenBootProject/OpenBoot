RWTexture3D<uint4> t : register(u0);
RWTexture1D<float4> t1 : register(u1);
[numthreads(4,4,4)] void main(uint3 id : SV_DispatchThreadID)
{
   t[id] = uint4(id.x, id.y, id.z, 1);
   t1[id.x] = float4(1, 2, 3, 4);
}
