// depth copy (the shape of ANGLE's PS_PassthroughDepth2D) and a depth from a varying
Texture2D<float> TextureF : register(t0);
SamplerState Sampler : register(s0);
float ps_passdepth(in float4 pos : SV_POSITION, in float2 tc : TEXCOORD0) : SV_Depth { return TextureF.Sample(Sampler, tc).r; }
struct O { float4 c : SV_Target0; float d : SV_Depth; };
O ps_vardepth(in float4 pos : SV_POSITION, in float4 col : COLOR0) { O o; o.c = col; o.d = col.z * 0.5 + 0.25; return o; }
