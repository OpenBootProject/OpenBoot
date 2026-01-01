RWTexture2DArray<float4> u : register(u0);
RWTexture2DArray<uint4> w : register(u1);
StructuredBuffer<float4> b : register(t0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
  float4 v = b[id.x + id.y * 8];
  u[uint3(id.xy, id.z + 1)] = v + u[uint3(id.xy, id.z)];
  w[uint3(id.xy, 2)] = asuint(v);
}
