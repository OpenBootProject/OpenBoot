TextureCubeArray t : register(t0); cbuffer c : register(b0) { uint level; };
float4 main() : SV_Target { uint w, h, e, n; t.GetDimensions(level, w, h, e, n); return float4(w, h, e, n); }
