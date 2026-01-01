// UAVATOM1: RWTexture2D<int> signed min / max (codes 5 / 7)
RWTexture2D<int> u : register(u2);
cbuffer b : register(b0) { int4 i; };
[numthreads(3, 1, 1)]
void main()
{
    InterlockedMax(u[uint2(0, 0)], i.x);
    InterlockedMin(u[uint2(1, 0)], i.y);
}
