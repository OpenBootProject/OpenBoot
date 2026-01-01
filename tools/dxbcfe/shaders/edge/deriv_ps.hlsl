// Skia-shaped derivative shaders (distance-field text, analytic AA), written for this probe
Texture2D<float4> T : register(t0);
SamplerState S : register(s0);
float4 ps_sdf(in float4 pos : SV_POSITION, in float2 uv : TEXCOORD0, in float4 col : COLOR0) : SV_Target0 {
  float d = T.Sample(S, uv).a - 0.5;
  float aa = 0.7071 * length(float2(ddx(d), ddy(d)));
  float a = smoothstep(-aa, aa, d);
  return col * a; }
float4 ps_fwidth(in float4 pos : SV_POSITION, in float2 uv : TEXCOORD0) : SV_Target0 {
  float2 w = fwidth(uv);
  return float4(w, 0, 1); }
float4 ps_ddcoarse(in float4 pos : SV_POSITION, in float4 v : TEXCOORD0) : SV_Target0 {
  return float4(ddx_coarse(v.x), ddy_coarse(v.y), ddx_coarse(v.z), ddy_coarse(v.w)); }
float4 ps_ddfine(in float4 pos : SV_POSITION, in float4 v : TEXCOORD0) : SV_Target0 {
  return float4(ddx_fine(v.x), ddy_fine(v.y), ddx_fine(v.z), ddy_fine(v.w)); }
float4 ps_aacircle(in float4 pos : SV_POSITION, in float2 p : TEXCOORD0, in float4 col : COLOR0) : SV_Target0 {
  float dist = length(p) - 1.0;
  float afw = fwidth(dist);
  float cov = saturate(0.5 - dist / afw);
  return col * cov; }
