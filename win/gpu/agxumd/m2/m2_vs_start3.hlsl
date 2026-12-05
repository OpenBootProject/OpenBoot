// Bridge container ub_v2_1 (generator v2 hardware list): the m2 vertex shader with a 6-entry position table, drawn with StartVertexLocation 3.
// D3D12 SV_VertexID is zero based (the compiler turns it into `vertex_id - first_vertex`, agx3_binding.h): with U8 = 3 delivered the shader reads P[0..2] (the proof triangle, same
// image as m2_vs.hlsl); with U8 missing (0) the hardware id 3..5 reads P[3..5], the decoy (the triangle upside down).
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
static const float4 P[6] = {
    float4(-0.8, -0.8, 0.5, 1.0), float4(0.8, -0.8, 0.5, 1.0), float4(0.0, 0.8, 0.5, 1.0),
    float4(-0.8, 0.8, 0.5, 1.0), float4(0.8, 0.8, 0.5, 1.0), float4(0.0, -0.8, 0.5, 1.0) };
VSOut main(uint vid : SV_VertexID)
{
    VSOut o;
    float4 p = P[vid];
    o.pos = float4(p.xy * p.z, p.z, p.w);
    o.col = float4(0.0, 0.5, 1.0, 1.0);
    return o;
}
