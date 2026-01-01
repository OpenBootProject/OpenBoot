// simple CS: structured buffers + groupshared + barrier
StructuredBuffer<float4> src : register(t0);
RWStructuredBuffer<float4> dst : register(u0);
groupshared float4 tmp[64];
[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
  tmp[gi] = src[id.x] * 2; GroupMemoryBarrierWithGroupSync(); dst[id.x] = tmp[63 - gi]; }
