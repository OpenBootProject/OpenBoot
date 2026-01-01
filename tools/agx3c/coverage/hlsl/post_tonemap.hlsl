// own: full-screen post pass: ACES tonemap + vignette + gamma
Texture2D<float4> hdr : register(t0);
SamplerState lin : register(s0);
cbuffer C : register(b0) { float exposure; float vig; float2 pad; };
float3 aces(float3 x) { return saturate((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14)); }
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 c = hdr.Sample(lin, uv).rgb * exposure;
    float2 d = uv - 0.5;
    c *= 1.0 - vig * dot(d, d) * 2.0;
    return float4(pow(aces(c), 1.0 / 2.2), 1);
}
