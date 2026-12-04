// d3d12scenes p9_k8 (P9HANG.md): as k16_ps with 4 taps = 8 samples (the step of the sample-count ladder between pass 6/7's 4 samples and pass 9's 16)
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
static const float4 g_taps[4] = { float4(0.5, 0, 0.26, 0), float4(1.5, 0, 0.14, 0), float4(2.5, 0, 0.07, 0), float4(3.5, 0, 0.03, 0) };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0
{
    float2 st = col.zw;
    float4 acc = 0;
    [unroll] for (int j = 0; j < 4; j++)
        acc += (texture0.Sample(sampler0, uv + g_taps[j].xy * st) + texture0.Sample(sampler0, uv - g_taps[j].xy * st)) * g_taps[j].z;
    return acc;
}
