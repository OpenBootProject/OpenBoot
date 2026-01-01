// section 14: integer int / 16 (Apple's constant-division form)
RWByteAddressBuffer b : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) { int x = (int)b.Load(id.x * 4); b.Store(id.x * 4 + 1024, (uint)(x / 16)); }
