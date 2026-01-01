// d3d12scenes p9_bx_pk (P9HANG.md round 6): p9_kx8's pixel program (kx8_ps: 8 taps in b0 = 16 samples of t0 / s0, uv + / - offset * step) on dwm's pass-9 interface, so it links with dwm's
// own vertex shader: uv = TEXCOORD1.xy, step = TEXCOORD2.zw (4 of dwm's 6 varying components). Body and constant layout as kx8_ps (taps at cb[0..7]).
cbuffer Constants : register(b0) { float4 g_tapInfos[8]; };
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
float4 main(float4 pos : SV_Position, float4 a : TEXCOORD1, float4 b : TEXCOORD2) : SV_Target0
{
    float2 uv = a.xy, st = b.zw;
    float4 acc = 0;
    [unroll] for (int j = 0; j < 8; j++) {
        float4 t = g_tapInfos[j];
        acc += (texture0.Sample(sampler0, uv + t.xy * st) + texture0.Sample(sampler0, uv - t.xy * st)) * t.z;
    }
    return acc;
}
