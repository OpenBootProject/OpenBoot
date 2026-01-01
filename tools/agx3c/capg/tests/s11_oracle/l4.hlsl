Texture2D<float4> t : register(t0); SamplerState s : register(s0); StructuredBuffer<float4> l : register(t1); RWStructuredBuffer<float4> o : register(u0);
[numthreads(4,4,1)] void main(uint3 id : SV_DispatchThreadID) { float4 v = l[id.x]; float4 w = l[id.x+16]; float2 uv = (float2(id.xy)+0.5)/4.0;
 float4 a = t.SampleLevel(s, uv, v.x) + t.SampleLevel(s, uv.yx, v.y) + t.SampleLevel(s, uv*2, v.z) + t.SampleLevel(s, uv*3, v.w)
  + t.SampleLevel(s, uv*4, w.x) + t.SampleLevel(s, uv*5, w.y) + t.SampleLevel(s, uv*6, w.z) + t.SampleLevel(s, uv*7, w.w); o[id.y*4+id.x] = a; }
