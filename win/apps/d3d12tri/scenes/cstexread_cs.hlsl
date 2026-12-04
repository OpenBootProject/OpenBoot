// compute texture read (E1, CAPTURE-G-COMPILER.md section 10): out[y * 4 + x] = t.Load(x, y) of a 4x4 RGBA8_UNORM texture (op16445 through the texture pair)
Texture2D<float4> t : register(t0);
RWStructuredBuffer<float4> o : register(u0);
[numthreads(4, 4, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    o[id.y * 4 + id.x] = t.Load(int3(id.xy, 0));
}
