Texture2D t : register(t0); SamplerState s : register(s0);
struct PI { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 main(PI i) : SV_Target { return t.SampleBias(s, i.uv, 4.0); }
