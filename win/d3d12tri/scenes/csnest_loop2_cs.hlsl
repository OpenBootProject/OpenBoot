// CAPTURE-G-COMPILER.md section 18 (hardware gate of the nest numbers): a loop in a loop with data-dependent trip counts and a break at both levels (each break before the updates of
// its iteration: no loop-exit phi); o[lane] = the accumulator, the trip counts and bit 31 (the lane came back after both loops), o[256 + lane] = the last inner trip count + 0x100 * the
// outer trips seen inside the inner loop.  CPU reference: cs_nest_want in d3d12scenes.cpp.
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint u = id.x * 0x9e3779b1u ^ add;
    uint n = (u >> 28) + 1, m = ((u >> 24) & 7) + 1, la = (u & 0xff) + 16, lb = ((u >> 8) & 0x3f) + 8;
    uint acc = 0, ti = 0, tj = 0;
    [loop] for (uint i = 0; i < n; i++) {
        if (acc > la) break;
        ti++;
        [loop] for (uint j = 0; j < m; j++) {
            if ((acc & 0x3f) > lb) break;
            acc += i * 3 + j + 1;
            tj++;
            o[256 + id.x] = j | (i << 8);
        }
    }
    o[id.x] = (acc & 0xffff) | (ti << 16) | (tj << 20) | 0x80000000u;
}
