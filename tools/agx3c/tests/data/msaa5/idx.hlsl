float4 main(uint id : SV_SampleIndex) : SV_Target
{
    return float4(id * 0.25f, 0.0f, 0.0f, 1.0f);
}
