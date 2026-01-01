// d3d12scenes: dual-source blending (SV_Target1 is the second source: the captured r_bl_dual shader returns the interpolated colour and the constant (0.25, 0.5, 0.75, 0.5)).
struct PSOut { float4 col : SV_Target0; float4 src1 : SV_Target1; };
PSOut main(float4 pos : SV_Position, float4 col : COLOR0)
{
    PSOut o;
    o.col = col;
    o.src1 = float4(0.25f, 0.5f, 0.75f, 0.5f);
    return o;
}
