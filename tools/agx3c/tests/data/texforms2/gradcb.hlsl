SamplerState s : register(s0); Texture2D<float4> t : register(t0); cbuffer c : register(b0) { float4 grad; };
float4 main(float4 p : SV_Position) : SV_Target { return t.SampleGrad(s, float2(0.5, 0.5), grad.xy, grad.zw); }
