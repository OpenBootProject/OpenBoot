float4 main(float4 c : COLOR) : SV_Target
{
    return float4(floor(c.x) + trunc(c.y), ceil(c.z) + sqrt(c.w), round(c.x * c.y), frac(c.z * c.w));
}
