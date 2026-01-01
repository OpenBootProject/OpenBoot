RWStructuredBuffer<uint> o : register(u0);
StructuredBuffer<float> a : register(t0);
[numthreads(64,1,1)] void main(uint3 t : SV_DispatchThreadID)
{
    float x = a[t.x], y = a[t.x + 64];
    o[t.x * 4 + 0] = (x == y) ? 1u : 2u;
    o[t.x * 4 + 1] = (x != y) ? 3u : 4u;
    o[t.x * 4 + 2] = (x < y) ? 5u : 6u;
    o[t.x * 4 + 3] = (x >= y) ? 7u : 8u;
}
