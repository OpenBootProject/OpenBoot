// d3d12scenes psload (section 13, gate 12.5 c): Load of the 4x4 test image at SV_Position / 16 (64x64 target: one texel per 16x16 block); no sampler is declared, the Load sampler is element 1.
Texture2D<float4> tex : register(t0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR0) : SV_Target0 { return tex.Load(int3(uint2(pos.xy) >> 4, 0)) * col; }
