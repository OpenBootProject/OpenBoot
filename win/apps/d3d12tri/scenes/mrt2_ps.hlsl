// d3d12scenes (CAPTURE-G-GEN 10): 2 render targets written by one pixel shader, a different function of the vertex colour in each (scene mrt2)
struct PSOut { float4 t0 : SV_Target0; float4 t1 : SV_Target1; };
PSOut main(float4 pos : SV_Position, float4 col : COLOR0)
{
    PSOut o;
    o.t0 = col;
    o.t1 = col.bgra;
    return o;
}
