// d3d12scenes p9_k7 (P9HANG.md round 2, the sample-count ladder): as k8_ps with 3 symmetric tap pair(s) and a centre tap = 7 samples
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
static const float4 g_taps[3] = { float4(0.5, 0, 0.26, 0), float4(1.5, 0, 0.14, 0), float4(2.5, 0, 0.07, 0) };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0
{
    float2 st = col.zw;
    float4 acc = 0;
    acc += texture0.Sample(sampler0, uv) * 0.3;
    [unroll] for (int j = 0; j < 3; j++)
        acc += (texture0.Sample(sampler0, uv + g_taps[j].xy * st) + texture0.Sample(sampler0, uv - g_taps[j].xy * st)) * g_taps[j].z;
    return acc;
}
