RWTexture2D<uint> rw : register(u0);
float4 main(float4 p : SV_Position) : SV_Target
{
    uint2 q = uint2(p.xy);
    uint o;
    InterlockedCompareExchange(rw[q], 0, 7, o);
    return float4(1, 0, 0, 1);
}
