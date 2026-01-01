// GG5SPEC A.1 / A.2: device atomics with a result at a data-dependent address, exchange, compare-exchange, with and without a result
RWByteAddressBuffer a : register(u0);
RWStructuredBuffer<uint> o : register(u1);
StructuredBuffer<uint> idx : register(t0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = idx[id.x] * 4, r;
    a.InterlockedAdd(i, 1, r);
    o[8 * id.x + 0] = r;
    a.InterlockedMin(i + 4, id.x, r);
    o[8 * id.x + 1] = r;
    a.InterlockedMax(i + 8, id.x, r);
    o[8 * id.x + 2] = r;
    a.InterlockedAnd(i + 12, id.x, r);
    o[8 * id.x + 3] = r;
    a.InterlockedOr(i + 16, id.x, r);
    o[8 * id.x + 4] = r;
    a.InterlockedXor(i + 20, id.x, r);
    o[8 * id.x + 5] = r;
    a.InterlockedExchange(i + 24, id.x, r);
    o[8 * id.x + 6] = r;
    a.InterlockedCompareExchange(i + 28, id.x, id.x + 1, r);
    o[8 * id.x + 7] = r;
    a.InterlockedCompareStore(i + 32, 3, id.x);
}
