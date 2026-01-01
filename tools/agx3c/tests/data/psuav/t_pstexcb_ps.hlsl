RWTexture2D<uint4> w : register(u0);
RWTexture2D<float4> rw : register(u1);
RWStructuredBuffer<uint> b : register(u2);
cbuffer C : register(b0) { float4 c[4]; };
float4 main(float4 p : SV_Position) : SV_Target
{
    uint2 q = uint2(p.xy);
    w[q] = uint4(q.x, q.y, 0, 1);
    rw[q] = rw[q] + c[q.x & 3];
    b[q.y * 64 + q.x] = q.x;
    return c[q.y & 3];
}
