// Vertex shader of the depth bridge container ub_v2_4 and of d3d12tri --depth: the vertex-buffer shader of the proven pair (tools/agxdxil/hlsl/tri_vs.hlsl, byte for byte the same source):
// position = (p.xy * p.z, p.z, p.w), colour passed through.  The application's vertices therefore carry p.xy = ndc.xy / p.z.  Built like the other m2 shaders:
//   dxc.exe -T vs_6_0 -E main -Od -Fo m2_tri_vs.dxil m2_tri_vs.hlsl     (build-vm, dxc 1.9.2609)
// The pixel shader is m2_ps (return col.bgra).
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(float4 pos : POSITION, float4 col : COLOR0) { VSOut o; o.pos = float4(pos.xy * pos.z, pos.z, pos.w); o.col = col; return o; }
