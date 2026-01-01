SamplerState s : register(s0); TextureCube<float4> t : register(t0);
float4 main(float4 p : SV_Position) : SV_Target { return float4(t.CalculateLevelOfDetail(s, float3(p.xy * 0.01, 0.5)), 0, 0, 1); }
