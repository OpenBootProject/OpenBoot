// GG2B3: pixel implicit-lod Sample of a cube texture (probes/tex f_forms fs_impl)
TextureCube<float4> tc : register(t2);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float3 d : TEXCOORD1) : SV_Target {
  return tc.Sample(s, d);
}
