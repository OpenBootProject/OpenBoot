// own: gaussian blur pixel pass, 5 taps, loop over constant offsets
Texture2D<float4> src : register(t0);
SamplerState lin : register(s0);
cbuffer C : register(b0) { float2 dir; float2 pad; };
static const float w[5] = { 0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216 };
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 c = src.Sample(lin, uv) * w[0];
    [unroll] for (int i = 1; i < 5; i++) {
        c += src.Sample(lin, uv + dir * i) * w[i];
        c += src.Sample(lin, uv - dir * i) * w[i];
    }
    return c;
}
