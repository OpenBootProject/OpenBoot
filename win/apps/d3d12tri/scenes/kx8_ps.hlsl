// d3d12scenes p9_kx8 (P9HANG.md): dwm's pass 9 pixel program as far as the dwmcore library tells it: SymmetricKernelX8 (dwmcore DXBC library "SymmetricKernelX5..Max", function 3) as a
// whole pixel shader: 8 symmetric taps = 16 samples of t0 / s0, the taps (offset xy, weight z) in the pixel constant buffer b0, the texel step in the interpolated colour's zw (the library takes uv in
// v0.xy and the step in v1.zw: the 4 + 2 components of tx_vs' varyings, the 0xa0a vertex outputs of pass 9)
cbuffer Constants : register(b0) { float4 g_tapInfos[8]; };
Texture2D<float4> texture0 : register(t0);
SamplerState sampler0 : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0
{
    float2 st = col.zw;
    float4 acc = 0;
    [unroll] for (int j = 0; j < 8; j++) {
        float4 t = g_tapInfos[j];
        acc += (texture0.Sample(sampler0, uv + t.xy * st) + texture0.Sample(sampler0, uv - t.xy * st)) * t.z;
    }
    return acc;
}
