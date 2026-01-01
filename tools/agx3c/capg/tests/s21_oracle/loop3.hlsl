// CAPTURE-G-COMPILER.md section 18: three nested loops inside an if (ParticleBinCullingCS's shape), breaks at every level
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint u = id.x * 0x9e3779b1u ^ add, acc = 0;
    if (u & 1) {
        [loop] for (uint i = 0; i < (u >> 29) + 1; i++) {
            if (acc > (u & 0xfff)) break;
            [loop] for (uint j = 0; j < ((u >> 26) & 7) + 1; j++) {
                if ((acc & 0xff) > ((u >> 8) & 0xff)) break;
                [loop] for (uint k = 0; k < ((u >> 23) & 7) + 1; k++) {
                    if ((acc & 0x3f) == 17) break;
                    acc += i * 7 + j * 3 + k + 1;
                    o[256 + id.x] = acc;
                }
            }
        }
    }
    o[id.x] = acc;
}
