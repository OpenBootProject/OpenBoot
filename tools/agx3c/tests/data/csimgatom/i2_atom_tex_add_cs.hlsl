// UAVATOM1: the smallest form, one image add without a result (oracle k_add)
RWTexture2D<uint> u : register(u0);
cbuffer b : register(b0) { uint4 v; };
[numthreads(3, 1, 1)]
void main()
{
    InterlockedAdd(u[uint2(2, 0)], v.x);
}
