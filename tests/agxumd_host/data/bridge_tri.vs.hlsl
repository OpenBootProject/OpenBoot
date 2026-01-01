// Stand-in for the shader bytes the D3D12 runtime hands to CreateVertexShader in the bridge test (agxumd S3).
// Meaning: the vertex shader tools/agxgen s2_r6_both_own.vert (our compiler's product pair_vs): position.xy scaled by position.z, colour passes through.
// The shader-cache key of the test is the FNV-1a 64 hash of the bytes of THIS file (agx_shader_key).
struct VSIn  { float4 pos : POSITION; float4 col : COLOR0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * i.pos.z, i.pos.z, i.pos.w);
    o.col = i.col;
    return o;
}
