Buffer<float> b : register(t0);
uint4 main() : SV_Target { uint w; b.GetDimensions(w); return w; }
