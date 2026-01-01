// d3d12scenes discard_cf (CAPTURE-G-COMPILER 19): discard inside an if and an else arm (one if-converted frame)
float4 main(float4 pos : SV_Position, float4 col : COLOR0) : SV_Target0
{
    float4 r = col;
    if (col.g > 0.5) { if (col.r < 0.3) discard; r.b = 1.0; }
    else { if (col.b < 0.4) discard; r = col.bgra; }
    return r;
}
