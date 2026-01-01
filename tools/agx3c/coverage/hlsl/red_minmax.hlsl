// own: min/max reduction with byte-address buffers
ByteAddressBuffer src : register(t0);
RWByteAddressBuffer dst : register(u0);
groupshared float shmin[128];
groupshared float shmax[128];
[numthreads(128, 1, 1)]
void CSMain(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex, uint3 dtid : SV_DispatchThreadID)
{
    float v = asfloat(src.Load(dtid.x * 4));
    shmin[gi] = v; shmax[gi] = v;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 64; s > 0; s >>= 1) {
        if (gi < s) { shmin[gi] = min(shmin[gi], shmin[gi + s]); shmax[gi] = max(shmax[gi], shmax[gi + s]); }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) { dst.Store(gid.x * 8, asuint(shmin[0])); dst.Store(gid.x * 8 + 4, asuint(shmax[0])); }
}
