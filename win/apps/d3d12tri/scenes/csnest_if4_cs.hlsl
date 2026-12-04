// CAPTURE-G-COMPILER.md section 18 (hardware gate of the nest numbers): four nested if / else with a store in every arm, each level to its own slot o[256 * k + lane]: the then arm
// writes c, the else arm c | 0x100 (c = the then arms taken so far, bit k-1); the last store (top level, every lane) writes c | the else level << 4 | bit 31 to o[lane].  CPU reference:
// cs_nest_want in d3d12scenes.cpp (every slot exact: a slot of an arm the lane did not take keeps the sentinel).
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint u = id.x * 0x9e3779b1u ^ add;
    uint c = 0, e = 0;
    if (u & 0x10000u) {
        c |= 1; o[256 + id.x] = c;
        if (u & 0x20000u) {
            c |= 2; o[512 + id.x] = c;
            if (u & 0x40000u) {
                c |= 4; o[768 + id.x] = c;
                if (u & 0x80000u) { c |= 8; o[1024 + id.x] = c; }
                else { e = 4; o[1024 + id.x] = c | 0x100; }
            } else { e = 3; o[768 + id.x] = c | 0x100; }
        } else { e = 2; o[512 + id.x] = c | 0x100; }
    } else { e = 1; o[256 + id.x] = c | 0x100; }
    o[id.x] = c | (e << 4) | 0x80000000u;
}
