RWTexture2D<int> rw : register(u0);
[earlydepthstencil]
float4 main(float4 p : SV_Position) : SV_Target
{
    uint2 q = uint2(p.xy);
    rw[q] = rw[q] + 1;
    return float4(1, 0, 0, 1);
}
