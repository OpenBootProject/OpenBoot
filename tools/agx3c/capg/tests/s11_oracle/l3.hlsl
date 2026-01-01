Texture2D<float4> t : register(t0); SamplerState s : register(s0); RWStructuredBuffer<float4> o : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { float2 uv = (float2(id.xy)+0.5)/4.0; float4 a = t.SampleLevel(s, uv, id.x*0.5); float4 b = t.SampleLevel(s, a.xy, a.z); float4 c = t.SampleLevel(s, b.xy, b.w); o[id.y*4+id.x] = a+b+c; }
