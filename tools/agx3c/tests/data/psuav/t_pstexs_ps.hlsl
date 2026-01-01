RWTexture2D<float4> t : register(u0);
Texture2D<float4> s : register(t0);
float4 main(float4 p : SV_Position) : SV_Target
{
    uint2 q = uint2(p.xy);
    t[q] = s.Load(int3(q, 0));
    return float4(0, 1, 0, 1);
}
