RWTexture2D<float> u : register(u0);
void main(float4 pos : SV_Position)
{
    uint w, h;
    u.GetDimensions(w, h);
    for (uint y = 0; y < h; ++y)
        for (uint x = 0; x < w; ++x)
            u[uint2(x, y)] = 1.0f;
}
