Texture2D<float4> t : register(t0); cbuffer c : register(b0) { int2 q; };
float4 main(float4 p : SV_Position) : SV_Target { return t.Load(int3(q, 0), int2(0, 1)); }
