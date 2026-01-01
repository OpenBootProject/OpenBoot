// a float3 varying: the fixed output block of the base exports four components, the fourth is undefined in D3D12 and goes out as 0
struct VSOut { float4 pos : SV_Position; float3 col : COLOR0; };
VSOut main(float3 p : POSITION, float3 c : COLOR0)
{
    VSOut o;
    o.pos = float4(p, 1.0);
    o.col = c * 0.5;
    return o;
}
