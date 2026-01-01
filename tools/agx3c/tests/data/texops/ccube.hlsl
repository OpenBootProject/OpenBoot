TextureCube t : register(t0); SamplerComparisonState s : register(s0); cbuffer c : register(b0) { float ref; float3 d; };
float4 main(float4 p : SV_Position) : SV_Target { return t.SampleCmpLevelZero(s, float3(p.x / 640.0f, p.y / 480.0f, d.z), ref); }
