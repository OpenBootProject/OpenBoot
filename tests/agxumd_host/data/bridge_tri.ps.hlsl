// Stand-in for the shader bytes the D3D12 runtime hands to CreatePixelShader in the bridge test (agxumd S3).
// Meaning: the fragment shader s2_r6_both_own.frag (our compiler's product pair_fs): return col.bgra.
// The shader-cache key of the test is the FNV-1a 64 hash of the bytes of THIS file (agx_shader_key).
float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target
{
    return col.bgra;
}
