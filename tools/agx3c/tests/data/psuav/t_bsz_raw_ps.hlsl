RWByteAddressBuffer b : register(u1);
uint4 main() : SV_Target { uint w; b.GetDimensions(w); return w; }
