// two-texture blend with alpha test and a branch
cbuffer C : register(b0) { float mixv; float cutoff; float2 pad; };
Texture2D a : register(t0); Texture2D b : register(t1);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position, float4 col : COLOR, float2 uv : TEXCOORD0) : SV_Target {
  float4 x = a.Sample(s, uv), y = b.SampleLevel(s, uv, 0);
  float4 r = lerp(x, y, saturate(mixv));
  if (r.a < cutoff) discard;
  if (r.r > 0.9) r.rgb = 1 - r.rgb;
  return r * col;
}
