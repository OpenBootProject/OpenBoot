// textured quad, vertex-id generated (no vertex buffer)
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO main(uint id : SV_VertexID) { VO o; float2 p = float2((id << 1) & 2, id & 2); o.uv = p; o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
