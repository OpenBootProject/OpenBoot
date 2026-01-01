// own: 4-bone skinning vertex shader reading bones from a cbuffer array
cbuffer C : register(b0) { float4x4 vp; float4x4 bones[32]; };
struct VSIn { float3 pos : POSITION; float3 nrm : NORMAL; float2 uv : TEXCOORD0; uint4 idx : BLENDINDICES; float4 wt : BLENDWEIGHT; };
struct VSOut { float4 pos : SV_Position; float3 nrm : TEXCOORD1; float2 uv : TEXCOORD0; };
VSOut VSMain(VSIn i)
{
    float4x4 m = bones[i.idx.x] * i.wt.x + bones[i.idx.y] * i.wt.y + bones[i.idx.z] * i.wt.z + bones[i.idx.w] * i.wt.w;
    VSOut o;
    o.pos = mul(mul(float4(i.pos, 1), m), vp);
    o.nrm = mul(i.nrm, (float3x3)m);
    o.uv = i.uv;
    return o;
}
