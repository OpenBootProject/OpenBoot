RWStructuredBuffer<uint> o : register(u0);
RWStructuredBuffer<uint4> inp : register(u1);
groupshared uint g[256];
groupshared int gi[64];
[numthreads(64,1,1)]
void main(uint t : SV_GroupIndex, uint3 id : SV_DispatchThreadID)
{
    g[t] = 0; g[t+64] = 0; g[t+128] = 0; g[t+192] = 0; gi[t] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint4 v = inp[id.x];
    uint4 w = inp[id.x + 64];
    uint j = v.x & 15, k = v.y & 31;
    InterlockedAnd(g[j], v.z);
    InterlockedAnd(g[k + 32], w.x);
    InterlockedMin(g[j + 64], v.w);
    InterlockedXor(g[k + 96], w.y);
    InterlockedMin(gi[j], (int)w.z);
    InterlockedMax(gi[k + 16], (int)w.w);
    InterlockedMax(g[t + 128], v.y);
    InterlockedAdd(g[k + 192], w.z);
    InterlockedOr(g[j + 224], v.w);
    GroupMemoryBarrierWithGroupSync();
    o[id.x] = g[t] + (uint)gi[t] + g[t + 128];
}
