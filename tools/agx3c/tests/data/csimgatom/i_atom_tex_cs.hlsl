// UAVATOM1: vkd3d uav-atomics (RWTexture2D<uint>): every compute image atomic form, with and without a result
RWTexture2D<uint> u : register(u1);
cbuffer b : register(b0) { uint4 v; };
[numthreads(3, 1, 1)]
void main()
{
    uint old;
    InterlockedAnd(u[uint2(0, 0)], v.x);
    InterlockedCompareStore(u[uint2(1, 0)], v.y, v.x);
    InterlockedAdd(u[uint2(2, 0)], v.x);
    InterlockedOr(u[uint2(3, 0)], v.x);
    InterlockedMax(u[uint2(4, 0)], v.x);
    InterlockedMin(u[uint2(5, 0)], v.x);
    InterlockedXor(u[uint2(6, 0)], v.x);
    InterlockedExchange(u[uint2(7, 0)], v.x, old);
    InterlockedAdd(u[uint2(8, 0)], old == 2);
    InterlockedCompareExchange(u[uint2(9, 0)], v.y, v.x, old);
    InterlockedAdd(u[uint2(10, 0)], old == 5);
}
