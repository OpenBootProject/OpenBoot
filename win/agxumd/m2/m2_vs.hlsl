// M2 vertex shader: no vertex buffer, positions from SV_VertexID.
// The M2 shader pack aliases the compiled record of the proven vertex-buffer shader (tools/agxdxil/hlsl/tri_vs.hlsl): this source must therefore compute
// exactly what that record computes from the implicit vertex data (see M2-PREP.md): position = (p.xy * p.z, p.z, p.w), colour passed through.
// The colour table holds B, G, R, A (the pixel shader swizzles .bgra), so the triangle is R=1.0 G=0.5 B=0.0 A=1.0.
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
static const float4 P[3] = { float4(-0.8, -0.8, 0.5, 1.0), float4(0.8, -0.8, 0.5, 1.0), float4(0.0, 0.8, 0.5, 1.0) };
VSOut main(uint vid : SV_VertexID)
{
    VSOut o;
    float4 p = P[vid];
    o.pos = float4(p.xy * p.z, p.z, p.w);
    o.col = float4(0.0, 0.5, 1.0, 1.0);
    return o;
}
