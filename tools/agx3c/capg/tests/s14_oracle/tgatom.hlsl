// section 14: per-lane threadgroup atomics (InterlockedAdd / InterlockedOr without a result, colliding lanes) for the interpreter check (capg/tests/test_tgatom.py)
RWByteAddressBuffer i : register(u0);
RWByteAddressBuffer o : register(u1);
groupshared uint h[32];
[numthreads(64,1,1)]
void main(uint gi : SV_GroupIndex)
{
   if (gi < 32) h[gi] = 0;
   GroupMemoryBarrierWithGroupSync();
   uint v = i.Load(gi * 4);
   InterlockedAdd(h[v & 15], 1);
   InterlockedOr(h[16 + (v & 15)], 1u << (gi & 31));
   GroupMemoryBarrierWithGroupSync();
   if (gi < 32) o.Store(gi * 4, h[gi]);
}
