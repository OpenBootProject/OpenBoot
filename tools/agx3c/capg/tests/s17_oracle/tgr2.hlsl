RWStructuredBuffer<uint> o : register(u0);
RWStructuredBuffer<uint4> inp : register(u1);
groupshared uint g[256];
groupshared uint h[64];
[numthreads(64,1,1)]
void main(uint t : SV_GroupIndex, uint3 id : SV_DispatchThreadID)
{
    g[t] = 0; g[t+64] = 0; g[t+128] = 0; g[t+192] = 0; h[t] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint4 v = inp[id.x];
    uint4 w = inp[id.x + 64];
    uint j = v.x & 15, k = v.y & 31;
    uint r0, r1, r2, r3, r4, r5, r6, r7, r8;
    InterlockedAdd(g[j], v.z, r0);
    InterlockedAdd(g[k + 32], w.x, r1);
    InterlockedMax(g[j + 64], v.w, r2);
    InterlockedOr(g[k + 96], w.y, r3);
    InterlockedExchange(g[j + 128], w.z, r4);
    InterlockedAdd(g[k + 160], w.w, r5);
    InterlockedMax(g[j + 192], v.x, r6);
    InterlockedOr(h[k], v.y, r7);
    InterlockedAdd(h[j + 32], 1, r8);
    uint a = 0;
    a += r0 * v.x; a ^= r1 + w.y; a += r2 * v.z; a ^= r3 * w.x; a += r4 * w.w; a ^= r5 * v.y; a += r6 * w.z; a ^= r7 * v.w; a += r8;
    GroupMemoryBarrierWithGroupSync();
    o[id.x] = a + g[t] + h[t];
}
