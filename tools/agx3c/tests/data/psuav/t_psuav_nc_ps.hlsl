RWByteAddressBuffer u : register(u0);
void main(float4 pos : SV_Position)
{
    uint2 p = uint2(pos.xy);
    u.InterlockedAdd(0, 1);
}
