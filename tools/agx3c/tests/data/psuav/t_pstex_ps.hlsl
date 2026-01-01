RWTexture2D<uint4> w : register(u0);
RWTexture2D<float4> rw : register(u1);
cbuffer C : register(b0) { float4 c; };
float4 main(float4 p : SV_Position) : SV_Target
{
    uint2 q = uint2(p.xy);
    w[q] = uint4(q.x, q.y, 0, 1);
    rw[q] = rw[q] + float4(1, 0, 0, 0);
    return c;
}
