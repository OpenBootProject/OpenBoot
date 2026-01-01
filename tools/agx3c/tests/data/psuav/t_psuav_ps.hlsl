RWStructuredBuffer<uint> u : register(u1);
float4 main(float4 pos : SV_Position) : SV_Target
{
    uint2 p = uint2(pos.xy);
    u[p.y * 64 + p.x] = p.x + p.y;
    return float4(1, 0, 0, 1);
}
