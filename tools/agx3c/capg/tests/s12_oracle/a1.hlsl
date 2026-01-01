ByteAddressBuffer src : register(t0);
RWByteAddressBuffer dst : register(u0);
[numthreads(64,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint o = id.x * 36 + 12;
  uint4 v = src.Load4(o);
  uint2 w = src.Load2(o + 16);
  dst.Store4(id.x * 28 + 4, v);
  dst.Store2(id.x * 28 + 20, w);
}
