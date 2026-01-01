// section 14: every constant-division form of the oracle kernels in one program, for the interpreter check (capg/tests/test_divconst.py)
RWByteAddressBuffer i : register(u0);
RWByteAddressBuffer o : register(u1);
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
   uint u = i.Load(id.x * 4); int s = (int)u; uint b = id.x * 64;
   o.Store(b + 0, u / 16); o.Store(b + 4, u % 16); o.Store(b + 8, (uint)(s / 16)); o.Store(b + 12, (uint)(s % 16));
   o.Store(b + 16, u / 3); o.Store(b + 20, u % 3); o.Store(b + 24, (uint)(s / 3)); o.Store(b + 28, (uint)(s % 3));
   o.Store(b + 32, u / 7); o.Store(b + 36, u % 7); o.Store(b + 40, (uint)(s / 7)); o.Store(b + 44, (uint)(s % 7));
   o.Store(b + 48, u / 14); o.Store(b + 52, (uint)(s / -7)); o.Store(b + 56, (uint)(s % -16)); o.Store(b + 60, (uint)(s / 641));
}
