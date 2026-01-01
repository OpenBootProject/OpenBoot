SamplerState s : register(s0); Texture2D<float4> t : register(t0);
float4 main(float4 p : SV_Position) : SV_Target { return float4(t.CalculateLevelOfDetail(s, p.xy * 0.01), t.CalculateLevelOfDetailUnclamped(s, p.xy * 0.01), 0, 1); }
