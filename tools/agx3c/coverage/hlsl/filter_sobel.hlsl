// own: sobel edge filter, texture loads, no groupshared
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
float lum(float4 c) { return dot(c.rgb, float3(0.299, 0.587, 0.114)); }
[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    int3 p = int3(id.xy, 0);
    float tl = lum(src.Load(p + int3(-1, -1, 0))), t = lum(src.Load(p + int3(0, -1, 0))), tr = lum(src.Load(p + int3(1, -1, 0)));
    float l = lum(src.Load(p + int3(-1, 0, 0))), r = lum(src.Load(p + int3(1, 0, 0)));
    float bl = lum(src.Load(p + int3(-1, 1, 0))), b = lum(src.Load(p + int3(0, 1, 0))), br = lum(src.Load(p + int3(1, 1, 0)));
    float gx = -tl - 2 * l - bl + tr + 2 * r + br;
    float gy = -tl - 2 * t - tr + bl + 2 * b + br;
    dst[id.xy] = float4(sqrt(gx * gx + gy * gy).xxx, 1);
}
