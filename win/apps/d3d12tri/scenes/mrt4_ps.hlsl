// d3d12scenes (CAPTURE-G-GEN 10): 4 render targets written by one pixel shader, a different function of the vertex colour in each (scene mrt4)
struct PSOut { float4 t0 : SV_Target0; float4 t1 : SV_Target1; float4 t2 : SV_Target2; float4 t3 : SV_Target3; };
PSOut main(float4 pos : SV_Position, float4 col : COLOR0)
{
    PSOut o;
    o.t0 = col;
    o.t1 = col.bgra;
    o.t2 = float4(1.0f - col.rgb, 1.0f);
    o.t3 = float4(col.rgb * 0.5f, 1.0f);
    return o;
}
