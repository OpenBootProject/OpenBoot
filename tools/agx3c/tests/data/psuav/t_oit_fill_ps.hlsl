// OITCHAIN part B: OIT11 FillDeepBufferPS as written (OIT_PS.hlsl): InterlockedAdd on a RWTexture2D<uint> WITH a used result, beside a CBV and three typed UAV buffers.
RWTexture2D<uint> fragmentCount   : register(u1);
RWBuffer<float>   deepBufferDepth : register(u2);
RWBuffer<uint4>   deepBufferColor : register(u3);
RWBuffer<uint>    prefixSum       : register(u4);
cbuffer CB : register(b0) { uint g_nFrameWidth : packoffset(c0.x); uint g_nFrameHeight : packoffset(c0.y); uint g_nReserved0 : packoffset(c0.z); uint g_nReserved1 : packoffset(c0.w); }
struct SceneVS_Output { float4 pos : SV_POSITION; float4 color : COLOR0; };
void main(SceneVS_Output input)
{
    uint x = input.pos.x, y = input.pos.y;
    uint fc;
    InterlockedAdd(fragmentCount[input.pos.xy], 1, fc);
    uint nPrefixSumPos = y * g_nFrameWidth + x;
    uint nDeepBufferPos;
    if (nPrefixSumPos == 0) nDeepBufferPos = fc; else nDeepBufferPos = prefixSum[nPrefixSumPos - 1] + fc;
    deepBufferDepth[nDeepBufferPos] = input.pos.z;
    deepBufferColor[nDeepBufferPos] = clamp(input.color, 0, 1) * 255;
}
