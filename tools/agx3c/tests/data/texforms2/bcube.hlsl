SamplerState s : register(s0); TextureCube<float4> t : register(t0); cbuffer c : register(b0) { float bias; };
float4 main(float4 p : SV_Position) : SV_Target { return t.SampleBias(s, float3(p.xy * 0.01, 0.5), bias); }
