Texture2D<float4> t : register(t0); SamplerState s : register(s0); RWStructuredBuffer<float4> o : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { o[id.y*4+id.x] = t.SampleLevel(s, (float2(id.xy)+0.5)/4.0, id.x*0.5); }
