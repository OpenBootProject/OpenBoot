// discard inside control flow (Skia clip / coverage shapes), written for this probe
cbuffer C : register(b0) { float4 k; };
float4 ps_discard_if(in float4 pos : SV_POSITION, in float4 col : COLOR0) : SV_Target0 {
  if (col.w > 0.0) { if (col.x < 0.25) discard; }
  return col; }
float4 ps_discard_cb(in float4 pos : SV_POSITION, in float4 col : COLOR0) : SV_Target0 {
  if (col.x < k.x) discard;
  return col; }
float4 ps_discard_else(in float4 pos : SV_POSITION, in float4 col : COLOR0) : SV_Target0 {
  float4 r = col;
  if (col.y > 0.5) { r = col.yxzw; } else { if (col.z < 0.5) discard; r.x = 1.0; }
  return r; }
float4 ps_clip(in float4 pos : SV_POSITION, in float4 col : COLOR0) : SV_Target0 {
  clip(col.w - 0.5);
  return col; }
