Texture2DMS<float> t : register(t0);
float4 main() : SV_Target { uint w, h, s; t.GetDimensions(w, h, s); return float4(w, h, s, 0); }
