RWStructuredBuffer<uint> o : register(u0);
RWStructuredBuffer<uint> inp : register(u1);
groupshared uint g[64];
groupshared int gi[64];
[numthreads(64,1,1)]
void main(uint t : SV_GroupIndex, uint3 id : SV_DispatchThreadID)
{
    g[t] = 0; gi[t] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint v = inp[id.x];
    uint j = v & 15;
    InterlockedMin(g[j], v);
    InterlockedMax(g[j + 16], v);
    InterlockedAnd(g[j + 32], v);
    InterlockedXor(g[j + 48], v);
    InterlockedMin(gi[j], (int)v);
    InterlockedMax(gi[j + 16], (int)v);
    GroupMemoryBarrierWithGroupSync();
    o[id.x] = g[t] + (uint)gi[t];
}
