RWTexture2D<float4> w : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { w[id.xy] = w[id.xy] + 1.0; }
