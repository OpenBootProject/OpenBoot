RWStructuredBuffer<uint> o : register(u0);
StructuredBuffer<uint> inb : register(t0);
[numthreads(64,1,1)] void main(uint3 t : SV_DispatchThreadID) {
  uint x = inb[t.x], n = x & 7;
  for (uint i = 0; i < n; i++) { if ((x >> i) & 1) { o[256 + t.x * 16 + i] = i * 3 + 1; } }
}
