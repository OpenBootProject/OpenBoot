Texture2D<float4> t : register(t0); SamplerState s : register(s0); StructuredBuffer<float2> l : register(t1); RWStructuredBuffer<float4> o : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { float2 v = l[id.x]; float2 uv = (float2(id.xy)+0.5)/4.0; o[id.y*4+id.x] = t.SampleLevel(s, uv, v.x) + t.SampleLevel(s, uv.yx, v.y); }
