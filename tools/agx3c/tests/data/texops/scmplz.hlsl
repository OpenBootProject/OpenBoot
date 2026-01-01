Texture2D t : register(t0);
SamplerComparisonState s : register(s0);
cbuffer c : register(b0) { float ref; };
float4 main(float4 position : SV_Position) : SV_Target
{
    return t.SampleCmpLevelZero(s, float2(position.x / 640.0f, position.y / 480.0f), ref);
}
