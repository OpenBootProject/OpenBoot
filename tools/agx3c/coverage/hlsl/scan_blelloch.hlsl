// own: Blelloch work-efficient exclusive scan
StructuredBuffer<uint> src : register(t0);
RWStructuredBuffer<uint> dst : register(u0);
groupshared uint tmp[512];
[numthreads(256, 1, 1)]
void CSMain(uint3 gid : SV_GroupID, uint t : SV_GroupIndex)
{
    uint base = gid.x * 512;
    tmp[2 * t] = src[base + 2 * t];
    tmp[2 * t + 1] = src[base + 2 * t + 1];
    uint off = 1;
    for (uint d = 256; d > 0; d >>= 1) {
        GroupMemoryBarrierWithGroupSync();
        if (t < d) { uint a = off * (2 * t + 1) - 1, b = off * (2 * t + 2) - 1; tmp[b] += tmp[a]; }
        off <<= 1;
    }
    if (t == 0) tmp[511] = 0;
    for (uint d2 = 1; d2 < 512; d2 <<= 1) {
        off >>= 1;
        GroupMemoryBarrierWithGroupSync();
        if (t < d2) { uint a = off * (2 * t + 1) - 1, b = off * (2 * t + 2) - 1; uint x = tmp[a]; tmp[a] = tmp[b]; tmp[b] += x; }
    }
    GroupMemoryBarrierWithGroupSync();
    dst[base + 2 * t] = tmp[2 * t];
    dst[base + 2 * t + 1] = tmp[2 * t + 1];
}
