RWTexture2D<uint> u : register(u0);
uint4 main(float4 pos : SV_Position) : SV_Target
{
    uint2 s;
    u.GetDimensions(s.x, s.y);
    return u[s * float2(pos.x / 640, pos.y / 480)];
}
