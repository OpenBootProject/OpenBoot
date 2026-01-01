Texture2D<float4> t : register(t1);
float4 main(float4 p : SV_Position) : SV_Target { uint w, h, l; t.GetDimensions(1, w, h, l); return float4(w, h, l, t.Load(int3(1, 1, 0)).x); }
