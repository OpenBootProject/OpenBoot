// own: shadow-map lookup with 3x3 PCF using SampleCmp
Texture2D<float> shadowMap : register(t0);
SamplerComparisonState cmp : register(s0);
cbuffer C : register(b0) { float4x4 lightVP; float3 ldir; float bias; float texel; float3 pad; };
struct PSIn { float4 pos : SV_Position; float3 wpos : TEXCOORD0; float3 nrm : TEXCOORD1; };
float4 PSMain(PSIn i) : SV_Target
{
    float4 lp = mul(float4(i.wpos, 1), lightVP);
    float3 uvz = lp.xyz / lp.w;
    float2 uv = uvz.xy * float2(0.5, -0.5) + 0.5;
    float s = 0;
    [unroll] for (int y = -1; y <= 1; y++)
      [unroll] for (int x = -1; x <= 1; x++)
        s += shadowMap.SampleCmpLevelZero(cmp, uv + float2(x, y) * texel, uvz.z - bias);
    s /= 9.0;
    float nl = saturate(dot(normalize(i.nrm), -ldir));
    return float4((nl * s + 0.1).xxx, 1);
}
