RWTexture2D<float> u : register(u0);
float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 s;
    u.GetDimensions(s.x, s.y);
    return u[s * float2(pos.x / 640, pos.y / 480)];
}
