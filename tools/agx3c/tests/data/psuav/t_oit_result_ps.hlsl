// OITCHAIN part B (oracle fs_result.dis): a pixel InterlockedAdd on a RWTexture2D<uint> WITH a used result and ONE UAV buffer (handle word U8).
RWTexture2D<uint> cnt : register(u1);
RWBuffer<uint>    buf : register(u2);
void main(float4 pos : SV_POSITION)
{
    uint fc;
    InterlockedAdd(cnt[uint2(pos.xy)], 1, fc);
    buf[fc] = fc;
}
