float4 main() : SV_Target
{
    return float4(GetRenderTargetSampleCount() * 0.25f, 0.0f, 0.0f, 1.0f);
}
