RWByteAddressBuffer h : register(u1);
RWStructuredBuffer<uint> o : register(u2);
[earlydepthstencil]
float4 main(float4 pos : SV_Position) : SV_Target
{
    uint2 p = uint2(pos.xy);
    uint s;
    h.InterlockedAdd(0, 1, s);
    o[s] = p.x | (p.y << 16);
    return float4(0, 1, 0, 1);
}
