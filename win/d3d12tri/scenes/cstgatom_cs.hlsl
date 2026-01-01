// section 14: per-lane threadgroup InterlockedAdd / InterlockedOr without a result (op12636, the threadgroup base word); out[64 * group + gi] = h[gi & 31] of the group's histogram
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
groupshared uint h[32];
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    uint v = (id.x * 0x9e3779b1u) >> 28;      // before the if: a thread-id read still pending at a push is refused by the waits pass (11.2 "token pending at a push")
    if (gi < 32) h[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    InterlockedAdd(h[v], 1);
    InterlockedOr(h[16 + v], 1u << (gi & 31));
    GroupMemoryBarrierWithGroupSync();
    o[id.x] = h[gi & 31];
}
