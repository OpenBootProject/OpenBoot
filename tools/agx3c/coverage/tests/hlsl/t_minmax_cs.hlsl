// imin / imax / umin / umax: compare + select
StructuredBuffer<int> a : register(t0);
StructuredBuffer<uint> b : register(t1);
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    int s = max(min(a[id.x], 7), -2);
    uint u = max(min(b[id.x], 100u), 3u);
    o[id.x] = (uint)s + u;
}
