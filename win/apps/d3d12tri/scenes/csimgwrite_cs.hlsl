// compute image write (E1, CAPTURE-G-COMPILER.md section 10): w[x, y] = (x / 4, y / 4, 1, 0) into a 4x4 RGBA8_UNORM RW texture (op11840, window of 8 uniform words)
RWTexture2D<float4> w : register(u0);
[numthreads(4, 4, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    w[id.xy] = float4(id.x * 0.25, id.y * 0.25, 1.0, 0.0);
}
