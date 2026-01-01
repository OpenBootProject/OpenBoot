RWTexture2D<float> u : register(u0);
float4 main(float4 pos : SV_Position) : SV_Target
{
    uint w, h;
    u.GetDimensions(w, h);
    return u[uint2(pos.x, pos.y) % uint2(w, h)];
}
