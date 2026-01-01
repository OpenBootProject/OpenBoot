// own: Hillis-Steele inclusive prefix sum of 256 uints per group
StructuredBuffer<uint> src : register(t0);
RWStructuredBuffer<uint> dst : register(u0);
RWStructuredBuffer<uint> sums : register(u1);
groupshared uint buf[2][256];
[numthreads(256, 1, 1)]
void CSMain(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID)
{
    uint p = 0;
    buf[0][tid.x] = src[dtid.x];
    GroupMemoryBarrierWithGroupSync();
    for (uint off = 1; off < 256; off <<= 1) {
        uint q = 1 - p;
        buf[q][tid.x] = tid.x >= off ? buf[p][tid.x] + buf[p][tid.x - off] : buf[p][tid.x];
        p = q;
        GroupMemoryBarrierWithGroupSync();
    }
    dst[dtid.x] = buf[p][tid.x];
    if (tid.x == 255) sums[gid.x] = buf[p][255];
}
