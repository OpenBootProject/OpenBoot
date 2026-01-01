// UAVATOM1: results of the image atomics stored to a buffer (the data comes from a constant-buffer load: its token wait goes onto a carrier, the flag word of op10966 / op10967 takes the waits of tokens 1..4 only); csimg-diag.shader_test
RWTexture2D<uint> u : register(u1);
RWStructuredBuffer<uint> o : register(u2);

uniform uint4 v;

    [numthreads(3, 1, 1)]
void main(uint id : SV_GroupIndex)
{
    uint old;
    InterlockedExchange(u[uint2(7, 0)], v.x, old);
    o[id] = old;
    InterlockedAdd(u[uint2(8, 0)], 1, old);
    o[4 + id] = old;
    InterlockedCompareExchange(u[uint2(9, 0)], v.y, v.x, old);
    o[8 + id] = old;
    InterlockedExchange(u[uint2(3, 0)], id + 20, old);
    o[12 + id] = old;
}
