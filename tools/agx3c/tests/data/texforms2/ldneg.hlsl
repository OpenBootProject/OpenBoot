Texture2D<float4> t : register(t0);
float4 main(float4 p : SV_Position) : SV_Target { return t.Load(int3(p.xy, 0), int2(-2, 0)); }
