Texture2DMS<float> t;
float4 main(uint i : A) : SV_Target
{
    float2 p = t.GetSamplePosition(i);
    return float4(p, 0, 1);
}
