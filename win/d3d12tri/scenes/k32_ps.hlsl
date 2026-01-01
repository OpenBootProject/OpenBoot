// d3d12scenes p9_k32 (P9HANG.md round 3): as k16_ps with 16 symmetric tap pairs = 32 samples (more samples than the 16 windows of round 2: Apple stages U0..U39 for k20 / k24)
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
static const float4 g_taps[16] = { float4(0.5, 0, 0.025, 0), float4(1.5, 0, 0.024, 0), float4(2.5, 0, 0.023, 0), float4(3.5, 0, 0.023, 0), float4(4.5, 0, 0.022, 0), float4(5.5, 0, 0.021, 0), float4(6.5, 0, 0.020, 0), float4(7.5, 0, 0.020, 0), float4(8.5, 0, 0.019, 0), float4(9.5, 0, 0.018, 0), float4(10.5, 0, 0.017, 0), float4(11.5, 0, 0.016, 0), float4(12.5, 0, 0.016, 0), float4(13.5, 0, 0.015, 0), float4(14.5, 0, 0.014, 0), float4(15.5, 0, 0.013, 0) };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0
{
    float2 st = col.zw;
    float4 acc = 0;
    [unroll] for (int j = 0; j < 16; j++)
        acc += (texture0.Sample(sampler0, uv + g_taps[j].xy * st) + texture0.Sample(sampler0, uv - g_taps[j].xy * st)) * g_taps[j].z;
    return acc;
}
