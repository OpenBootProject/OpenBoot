// INTEGRATION.md 035: csimgwrite at the shape of the capture c2_twr_lin_rgba8: 16x16 RW texture, 8x8 threads, 2x2 groups; w[x, y] = (x / 16, y / 16, 1, 0)
RWTexture2D<float4> w : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    w[id.xy] = float4(id.x * 0.0625, id.y * 0.0625, 1.0, 0.0);
}
