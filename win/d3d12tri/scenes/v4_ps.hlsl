// d3d12scenes: scene vary4, pixel shader: combines the four interpolated varyings (colour, uv, normal, scalar) without any texture.
float4 main(float4 pos : SV_Position, float4 col : COLOR0, float2 uv : TEXCOORD0, float3 nrm : NORMAL0, float k : TEXCOORD1) : SV_Target0
{
    return float4(col.r * (0.5 + 0.5 * nrm.z) + uv.x * 0.25, col.g * k + uv.y * 0.25, col.b + nrm.x * 0.125, col.a);
}
