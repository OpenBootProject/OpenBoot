// d3d12scenes p9_k16 (P9HANG.md): as kx8_ps (16 samples of t0 / s0, step in col.zw) but the taps are literals: no constant buffer (sample count without the CBV loads)
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
static const float4 g_taps[8] = { float4(0.5, 0, 0.14, 0), float4(1.5, 0, 0.12, 0), float4(2.5, 0, 0.09, 0), float4(3.5, 0, 0.07, 0),
                                  float4(4.5, 0, 0.04, 0), float4(5.5, 0, 0.02, 0), float4(6.5, 0, 0.01, 0), float4(7.5, 0, 0.01, 0) };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0
{
    float2 st = col.zw;
    float4 acc = 0;
    [unroll] for (int j = 0; j < 8; j++)
        acc += (texture0.Sample(sampler0, uv + g_taps[j].xy * st) + texture0.Sample(sampler0, uv - g_taps[j].xy * st)) * g_taps[j].z;
    return acc;
}
