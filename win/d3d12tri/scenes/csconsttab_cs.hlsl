// section 15 (CAPTURE-G-COMPILER.md): a local constant table read with a dynamic index -> the compiler's constant-data buffer (binding class 6, the slot's root-constant pool), checked on the CPU;
// out[tid] = W[(tid * 0x9e3779b1 ^ add) >> 28] (16 entries: more than the 4 a select chain keeps) + S[(tid & 1) + ((tid >> 1) & 1)] (3 entries: a select chain)
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
static const uint W[16] = { 0x11, 0x2203, 0x330005, 0x44000007, 0x55, 0x6609, 0x77000b, 0x8800000d, 0x99, 0xaa11, 0xbb0013, 0xcc000015, 0xdd, 0xee19, 0xff001b, 0x1000001d };
static const uint S[3] = { 0x100, 0x20000, 0x3000000 };
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint u = id.x * 0x9e3779b1u ^ add;
    o[id.x] = W[u >> 28] + S[(id.x & 1) + ((id.x >> 1) & 1)];
}
