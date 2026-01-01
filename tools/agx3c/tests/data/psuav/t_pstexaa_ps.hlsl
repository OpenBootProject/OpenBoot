RWTexture2D<int> u : register(u0);
void main(float4 p : SV_Position)
{
    InterlockedAdd(u[uint2(0, 0)], 1);
}
