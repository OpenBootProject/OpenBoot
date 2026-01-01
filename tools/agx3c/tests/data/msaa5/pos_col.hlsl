float4 main() : SV_Target
{
    float2 p = GetRenderTargetSamplePosition(1);
    return float4(p.x + 0.5f, p.y + 0.5f, 0.0f, 1.0f);
}
