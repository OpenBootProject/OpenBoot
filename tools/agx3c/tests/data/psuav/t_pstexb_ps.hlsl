RWTexture2D<float4> t : register(u0);
RWStructuredBuffer<uint> b : register(u1);
cbuffer C : register(b1) { float4 c; };
float4 main(float4 p : SV_Position) : SV_Target
{
    uint2 q = uint2(p.xy);
    t[q] = c;
    b[q.y * 64 + q.x] = q.x;
    return float4(0, 1, 0, 1);
}
