// CAPTURE-G-COMPILER.md section 18 (hardware gate of the nest numbers): a loop holding an if / else with a store in both arms and, in the then arm, an if with a store and a break;
// slots: o[256 + lane] = acc of the last then arm, o[512 + lane] = acc of the last else arm, o[768 + lane] = acc | 0x10000 at the break; o[lane] = the trip count << 16 | the number of
// then arms << 8 | bit 31 (the lane came back after the loop; both counts are updated at the end of an iteration: no loop-exit phi).  CPU reference: cs_nest_want in d3d12scenes.cpp.
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint u = id.x * 0x9e3779b1u ^ add;
    uint n = (u >> 27) + 1, lim = (u & 0x1ff) + 32;
    uint acc = 0, t = 0, nt = 0;
    [loop] for (uint i = 0; i < n; i++) {
        uint th = (u >> i) & 1;
        if (th) {
            acc += i * 5 + 3;
            o[256 + id.x] = acc;
            if (acc > lim) { o[768 + id.x] = acc | 0x10000; break; }
        } else {
            acc ^= i + 1;
            o[512 + id.x] = acc;
        }
        t++;
        nt += th;
    }
    o[id.x] = (t << 16) | (nt << 8) | 0x80000000u;
}
