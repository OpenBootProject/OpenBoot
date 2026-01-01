struct VI { float4 pos : POSITION; float4 a : A; float4 b : B; float4 c : C; float2 d : D; float2 e : E; float4 f : F; float g: G; };
struct VO { float4 pos : SV_Position; float4 c : COLOR; };
VO main(VI v) { VO o; o.pos = v.pos; o.c = v.a + v.b + v.c + float4(v.d, v.e) + v.f + v.g; return o; }
