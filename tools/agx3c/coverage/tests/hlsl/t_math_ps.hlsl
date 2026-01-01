// rcp / rsqrt / exp2 / log2 reach the back end as frcp / frsq / fexp2 / flog2
float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return float4(rcp(uv.x + 1.0), rsqrt(uv.y + 1.0), exp2(uv.x), log2(uv.y + 1.0));
}
