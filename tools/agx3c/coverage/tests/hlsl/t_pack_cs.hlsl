// regression: iadd(pack_half_2x16, constant) used to abort in nir_scalar_chase_alu_src (the address matcher chased the sized source of pack_half_2x16)
StructuredBuffer<float> x : register(t0);
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint p = f32tof16(x[id.x]) | (f32tof16(x[id.x + 1]) << 16);
    o[id.x] = p + 8u;
}
