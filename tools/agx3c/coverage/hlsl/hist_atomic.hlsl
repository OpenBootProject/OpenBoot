// own: histogram with InterlockedAdd on groupshared + global
Texture2D<float4> img : register(t0);
RWStructuredBuffer<uint> hist : register(u0);
groupshared uint lh[256];
[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    lh[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    float4 c = img.Load(int3(dtid.xy, 0));
    uint l = (uint)(saturate(dot(c.rgb, float3(0.299, 0.587, 0.114))) * 255.0);
    InterlockedAdd(lh[l], 1);
    GroupMemoryBarrierWithGroupSync();
    InterlockedAdd(hist[gi], lh[gi]);
}
