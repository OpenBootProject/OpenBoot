RWTexture2D<float4> w : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { w[id.xy] = float4(id.x/4.0, id.y/4.0, 0.5, 1.0); }
