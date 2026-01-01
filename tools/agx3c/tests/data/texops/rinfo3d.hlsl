Texture3D t : register(t0); cbuffer c : register(b0) { uint level; };
float4 main() : SV_Target { float w, h, d, n; t.GetDimensions(level, w, h, d, n); return float4(w, h, d, n); }
