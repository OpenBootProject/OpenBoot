Texture2D<float4> t : register(t0); RWTexture2D<float4> w : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { w[id.xy] = t[id.xy] * 2.0; }
