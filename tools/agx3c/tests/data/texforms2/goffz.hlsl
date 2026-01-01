SamplerState s : register(s0); Texture2D<float4> t : register(t0); cbuffer c : register(b0) { float2 uv; };
float4 main(float4 p : SV_Position) : SV_Target { return t.GatherBlue(s, uv, int2(1, 0)); }
