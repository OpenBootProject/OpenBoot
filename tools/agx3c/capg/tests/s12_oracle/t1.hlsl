RWTexture2DArray<float4> u : register(u0);
StructuredBuffer<float4> b : register(t0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
  float4 v = b[id.x + id.y * 8];
  u[uint3(id.xy, id.z)] = v;
}
