// Wine's test_sample_mask pixel shader
float4 main(in float4 pos : SV_Position, out uint sample_mask : SV_Coverage) : SV_Target
{
    sample_mask = 0x5;
    return float4(1.0, 1.0, 1.0, 1.0);
}
