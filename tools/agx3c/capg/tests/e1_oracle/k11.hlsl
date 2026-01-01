Texture2D<float4> t : register(t0); SamplerState s0 : register(s0); SamplerState s1 : register(s1); RWStructuredBuffer<float4> o : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { o[id.y*4+id.x] = t.SampleLevel(s1, (float2(id.xy)+0.5)/4.0, 0) + t.SampleLevel(s0, float2(0.5,0.5), 1.0); }
