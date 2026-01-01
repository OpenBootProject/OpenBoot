// own: separable 9-tap box blur with groupshared line cache
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
cbuffer C : register(b0) { int2 dim; };
groupshared float4 line[256 + 8];
[numthreads(256, 1, 1)]
void CSMain(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    int x = (int)(gid.x * 256 + tid.x);
    int y = (int)gid.y;
    line[tid.x + 4] = src.Load(int3(clamp(x, 0, dim.x - 1), y, 0));
    if (tid.x < 4) line[tid.x] = src.Load(int3(clamp(x - 4, 0, dim.x - 1), y, 0));
    if (tid.x >= 252) line[tid.x + 8] = src.Load(int3(clamp(x + 4, 0, dim.x - 1), y, 0));
    GroupMemoryBarrierWithGroupSync();
    float4 s = 0;
    [unroll] for (int i = 0; i < 9; i++) s += line[tid.x + i];
    if (x < dim.x) dst[int2(x, y)] = s / 9.0;
}
