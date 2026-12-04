RWStructuredBuffer<uint4> dst : register(u0);
groupshared uint tmp[64];
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
  tmp[gi] = id.x * 3 + 1;
  GroupMemoryBarrierWithGroupSync();
  dst[id.x] = uint4(id.x, tmp[gi], tmp[63 - gi] - (id.x & ~63u) * 3, 0xC0DE0000u | gi);
}
