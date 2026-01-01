RWTexture2D<uint4> w : register(u0);
void main(float4 p : SV_Position)
{
    uint2 q = uint2(p.xy);
    w[q] = uint4(q.x, q.y, 0, 1);
}
