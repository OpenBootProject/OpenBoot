// own: depth-only shadow vertex shader with world and light matrices
cbuffer C : register(b0) { float4x4 world; float4x4 lightVP; };
struct VSIn { float3 pos : POSITION; float3 nrm : NORMAL; };
struct VSOut { float4 pos : SV_Position; float3 wpos : TEXCOORD0; float3 nrm : TEXCOORD1; };
VSOut VSMain(VSIn i)
{
    VSOut o;
    float4 w = mul(float4(i.pos, 1), world);
    o.wpos = w.xyz;
    o.nrm = mul(i.nrm, (float3x3)world);
    o.pos = mul(w, lightVP);
    return o;
}
