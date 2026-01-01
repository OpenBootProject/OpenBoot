// OITCHAIN part A: a load from RWBuffer<uint4> viewed as R8G8B8A8_UINT is one word + four bit-field extracts.
RWBuffer<uint4> deepBufferColor : register(u3);
[earlydepthstencil] float4 main(float4 pos : SV_Position) : SV_Target
{
    uint4 v = deepBufferColor[(uint)pos.x];
    return float4(v) * (1.0 / 255.0);
}
