// section 16: threadgroup vector loads (op13249 vec2 / op13273 vec4) for the interpreter check capg/tests/test_tgvec.py: each lane stores four words of a uint4 element and two of a uint2
// element, then reads a neighbour's uint4 (one op13273) and uint2 (one op13249) at a constant offset
RWByteAddressBuffer i : register(u0);
RWByteAddressBuffer o : register(u1);
groupshared uint4 a[33];
groupshared uint2 b[34];
[numthreads(32,1,1)]
void main(uint gi : SV_GroupIndex)
{
   uint v = i.Load(gi * 4);
   a[gi] = uint4(v, v + 1, v * 3, v ^ 0x55);
   b[gi + 1] = uint2(v * 7, gi);
   if (gi == 0) { a[32] = uint4(1, 2, 3, 4); b[0] = uint2(5, 6); }
   GroupMemoryBarrierWithGroupSync();
   uint4 x = a[gi + 1];
   uint2 y = b[gi];
   o.Store4(gi * 24, x);
   o.Store2(gi * 24 + 16, y);
}
