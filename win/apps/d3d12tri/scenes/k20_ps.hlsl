// d3d12scenes p9_k20 (P9HANG.md round 3): as k16_ps with 10 symmetric tap pairs = 20 samples (more samples than the 16 windows of round 2: Apple stages U0..U39 for k20 / k24)
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
static const float4 g_taps[10] = { float4(0.5, 0, 0.040, 0), float4(1.5, 0, 0.038, 0), float4(2.5, 0, 0.036, 0), float4(3.5, 0, 0.034, 0), float4(4.5, 0, 0.032, 0), float4(5.5, 0, 0.030, 0), float4(6.5, 0, 0.028, 0), float4(7.5, 0, 0.026, 0), float4(8.5, 0, 0.024, 0), float4(9.5, 0, 0.022, 0) };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0
{
    float2 st = col.zw;
    float4 acc = 0;
    [unroll] for (int j = 0; j < 10; j++)
        acc += (texture0.Sample(sampler0, uv + g_taps[j].xy * st) + texture0.Sample(sampler0, uv - g_taps[j].xy * st)) * g_taps[j].z;
    return acc;
}
