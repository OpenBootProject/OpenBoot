SamplerState s : register(s0); Texture2D<float4> t : register(t0); cbuffer c : register(b0) { int2 size; int2 offset; };
float4 main(float4 p : SV_Position) : SV_Target { return t.Gather(s, p.xy / size, offset); }
