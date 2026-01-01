RWTexture2D<int> u : register(u1);
[earlydepthstencil]
float4 main(float4 p : SV_Position) : SV_Target
{
    InterlockedAdd(u[uint2(0, 0)], 1);
    return float4(1, 0, 0, 1);
}
