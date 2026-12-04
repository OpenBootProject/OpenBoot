// d3d12scenes (CAPTURE-G-GEN 10): 8 render targets written by one pixel shader, a different function of the vertex colour in each (scene mrt8)
struct PSOut { float4 t0 : SV_Target0; float4 t1 : SV_Target1; float4 t2 : SV_Target2; float4 t3 : SV_Target3; float4 t4 : SV_Target4; float4 t5 : SV_Target5; float4 t6 : SV_Target6; float4 t7 : SV_Target7; };
PSOut main(float4 pos : SV_Position, float4 col : COLOR0)
{
    PSOut o;
    o.t0 = col;
    o.t1 = col.bgra;
    o.t2 = float4(1.0f - col.rgb, 1.0f);
    o.t3 = float4(col.rgb * 0.5f, 1.0f);
    o.t4 = col.gbra;
    o.t5 = float4(col.rrr, 1.0f);
    o.t6 = float4(0.25f, 0.5f, 0.75f, 1.0f);
    o.t7 = float4(col.g, 0.0f, col.b, 1.0f);
    return o;
}
