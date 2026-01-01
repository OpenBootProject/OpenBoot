// D3D11On12-helper-like CS: typed UAV write, SRV load, raw buffer
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
ByteAddressBuffer raw : register(t1);
cbuffer C : register(b0) { uint2 size; uint2 off; };
[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  float4 v = src.Load(int3(id.xy + off, 0)); v.x += asfloat(raw.Load(0));
  dst[id.xy] = v; }
