RWStructuredBuffer<uint> u : register(u1);
float4 main(float4 pos : SV_Position) : SV_Target
{
    uint2 p = uint2(pos.xy);
    uint v = u[p.x];
    u[64 + p.x] = v + 1;
    return float4(asfloat(v), 0, 0, 1);
}
