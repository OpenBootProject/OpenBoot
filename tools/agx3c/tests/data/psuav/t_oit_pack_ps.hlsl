// OITCHAIN part A: OIT11 deepBufferColor store (RWBuffer<uint4> u3 viewed as R8G8B8A8_UINT) + prefixSum load; [earlydepthstencil] and pos.x so that only the typed-buffer format is under test.
RWBuffer<float> deepBufferDepth : register(u2);
RWBuffer<uint4> deepBufferColor : register(u3);
RWBuffer<uint>  prefixSum       : register(u4);
cbuffer CB : register(b0) { uint g_nFrameWidth : packoffset(c0.x); uint g_nFrameHeight : packoffset(c0.y); uint g_nReserved0 : packoffset(c0.z); uint g_nReserved1 : packoffset(c0.w); }
struct SceneVS_Output { float4 pos : SV_POSITION; float4 color : COLOR0; };
[earlydepthstencil] void main(SceneVS_Output input)
{
    uint x = input.pos.x, y = input.pos.y;
    uint p = y * g_nFrameWidth + x;
    uint d = p == 0 ? 0 : prefixSum[p - 1];
    deepBufferDepth[d] = input.pos.x;      // not pos.z: z with interpolated inputs is its own refusal (agx3_isel.c load_frag_coord, oracle f_zv)
    deepBufferColor[d] = clamp(input.color, 0, 1) * 255;
}
