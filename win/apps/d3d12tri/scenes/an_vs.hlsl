// d3d12scenes: scene attr_normal, vertex shader: POSITION float3, NORMAL float3, COLOR float4; the normal lights the colour in the vertex shader (one varying: the lit colour).
struct VSIn  { float3 pos : POSITION; float3 nrm : NORMAL0; float4 col : COLOR0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i)
{
    VSOut o;
    float d = dot(i.nrm, float3(0.3, 0.5, 0.8));
    o.pos = float4(i.pos, 1.0);
    o.col = float4(i.col.rgb * (0.5 + 0.5 * d), i.col.a);
    return o;
}
