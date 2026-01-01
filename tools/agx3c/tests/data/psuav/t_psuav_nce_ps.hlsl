RWStructuredBuffer<uint> u : register(u1);
[earlydepthstencil]
void main(float4 pos : SV_Position)
{
    uint2 p = uint2(pos.xy);
    u[p.y * 64 + p.x] = p.x + p.y;
}
