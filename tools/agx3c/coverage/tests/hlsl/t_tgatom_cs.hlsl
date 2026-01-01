// GG5SPEC A.4: threadgroup atomics with a result, the codes the 184 compiler refuses (min / max / and / xor, compare-exchange)
groupshared uint g[64];
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint l : SV_GroupIndex)
{
    uint r0, r1, r2, r3, r4;
    g[l] = l;
    GroupMemoryBarrierWithGroupSync();
    InterlockedMin(g[l & 7], l, r0);
    InterlockedAnd(g[8 + (l & 7)], l, r1);
    InterlockedXor(g[16 + (l & 7)], l, r2);
    InterlockedMax(g[24 + (l & 7)], l, r3);
    InterlockedCompareExchange(g[32 + (l & 7)], l, l + 1, r4);
    GroupMemoryBarrierWithGroupSync();
    o[id.x] = r0 + r1 + r2 + r3 + r4 + g[l ^ 1];
}
