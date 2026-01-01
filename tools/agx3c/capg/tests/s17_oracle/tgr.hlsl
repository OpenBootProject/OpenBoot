RWStructuredBuffer<uint> o : register(u0);
RWStructuredBuffer<uint> inp : register(u1);
groupshared uint g[64];
[numthreads(64,1,1)]
void main(uint t : SV_GroupIndex, uint3 id : SV_DispatchThreadID)
{
    g[t] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint v = inp[id.x];
    uint j = v & 15;
    uint a, b, c2, d;
    InterlockedAdd(g[j], 1, a);
    InterlockedMax(g[j + 16], v, b);
    InterlockedOr(g[j + 32], v, c2);
    InterlockedExchange(g[j + 48], v, d);
    GroupMemoryBarrierWithGroupSync();
    o[id.x] = g[t] + a * 3 + b * 5 + c2 * 7 + d;
}
