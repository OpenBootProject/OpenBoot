// d3d12scenes: scenes flat / flat_pv, pixel shader: smooth colour times the flat tint and the flat scalar (no texture).
float4 main(float4 pos : SV_Position, float4 col : COLOR0, nointerpolation float4 tint : TEXCOORD0, nointerpolation float k : TEXCOORD1) : SV_Target0
{
    return float4(col.r * tint.x, col.g * tint.y, col.b * tint.z, col.a * tint.w * k);
}
