// d3d12scenes: scene nopersp, pixel shader: smooth colour combined with the screen-linear uv (no texture).
float4 main(float4 pos : SV_Position, float4 col : COLOR0, noperspective float2 uv : TEXCOORD0) : SV_Target0
{
    return float4(col.r, col.g * 0.5 + uv.x * 0.5, col.b * 0.5 + uv.y * 0.5, 1.0);
}
