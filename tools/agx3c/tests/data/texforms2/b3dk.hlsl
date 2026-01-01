SamplerState s : register(s0); Texture3D<float4> t : register(t0);
float4 main(float4 p : SV_Position) : SV_Target { return t.SampleBias(s, float3(p.xy * 0.01, 0.5), 2.5); }
