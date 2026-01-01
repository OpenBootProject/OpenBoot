Texture2D t0 : register(t0); Texture2D t1 : register(t1); cbuffer c : register(b0) { uint level; };
float4 main() : SV_Target { uint w, h, n; t1.GetDimensions(level, w, h, n); return float4(w, h, n, 0); }
