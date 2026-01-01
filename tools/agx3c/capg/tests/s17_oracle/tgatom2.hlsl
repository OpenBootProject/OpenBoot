// section 17: threadgroup atomics min / max / and / xor without a result (op12636) and add / max / or / exchange WITH a result (op12668), colliding lanes, for the interpreter check (capg/tests/test_tgatom2.py)
RWByteAddressBuffer i : register(u0);
RWByteAddressBuffer o : register(u1);
groupshared uint h[64];
groupshared int hs[16];
[numthreads(64,1,1)]
void main(uint gi : SV_GroupIndex)
{
   h[gi] = (gi & 1) ? 0xffffffffu : 0u;
   if (gi < 16) hs[gi] = 0;
   GroupMemoryBarrierWithGroupSync();
   uint v = i.Load(gi * 4);
   uint j = v & 7;
   InterlockedMin(h[j], v);
   InterlockedMax(h[8 + j], v);
   InterlockedAnd(h[17 + 2 * j], v | 0x10000u);
   InterlockedXor(h[32 + j], v);
   InterlockedMin(hs[j], (int)v - 12);
   InterlockedMax(hs[8 + j], (int)v - 12);
   uint a, b, c, d;
   InterlockedAdd(h[40 + j], 1, a);
   InterlockedMax(h[48 + j], v, b);
   InterlockedOr(h[56 + (j & 3)], 1u << (gi & 31), c);
   InterlockedExchange(h[60 + (j & 3)], gi, d);
   GroupMemoryBarrierWithGroupSync();
   o.Store(gi * 4, h[gi]);
   o.Store(256 + gi * 4, a ^ (b << 8) ^ (c >> 3) ^ (d << 20));
   if (gi < 16) o.Store(512 + gi * 4, (uint)hs[gi]);
}
