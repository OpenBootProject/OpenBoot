RWStructuredBuffer<uint> outbuf : register(u0);
StructuredBuffer<uint> inbuf : register(t0);
groupshared uint tile[64];
[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    tile[gi] = inbuf[tid.x] * 3u + 1u;
    GroupMemoryBarrierWithGroupSync();
    uint n = tile[(gi + 1) & 63];
    outbuf[tid.x] = tile[gi] + n;
}
