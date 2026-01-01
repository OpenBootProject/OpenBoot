// own: SM 6.0 wave intrinsics
StructuredBuffer<float> src : register(t0);
RWStructuredBuffer<float> dst : register(u0);
[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    float v = src[id.x];
    float s = WaveActiveSum(v);
    float p = WavePrefixSum(v);
    dst[id.x] = s + p + (float)WaveGetLaneIndex();
}
