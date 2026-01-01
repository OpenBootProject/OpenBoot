// own: classic parallel sum reduction, groupshared tree, float
cbuffer C : register(b0) { uint n; };
StructuredBuffer<float> src : register(t0);
RWStructuredBuffer<float> dst : register(u0);
groupshared float sh[256];
[numthreads(256, 1, 1)]
void CSMain(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID)
{
    float v = dtid.x < n ? src[dtid.x] : 0.0f;
    sh[tid.x] = v;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 128; s > 0; s >>= 1) {
        if (tid.x < s) sh[tid.x] += sh[tid.x + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid.x == 0) dst[gid.x] = sh[0];
}
