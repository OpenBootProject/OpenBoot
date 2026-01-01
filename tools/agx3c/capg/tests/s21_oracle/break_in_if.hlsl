// CAPTURE-G-COMPILER.md section 18: a break inside an if of a loop whose value is used after the loop (the first csnest_mix): Apple issues `op593 #0x0, FLAG1, #0x3` inside the #1 scope
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint u = id.x * 0x9e3779b1u ^ add;
    uint n = (u >> 27) + 1, lim = (u & 0x1ff) + 32;
    uint acc = 0, t = 0;
    [loop] for (uint i = 0; i < n; i++) {
        t++;
        if ((u >> i) & 1) {
            acc += i * 5 + 3;
            o[256 + id.x] = acc;
            if (acc > lim) { o[768 + id.x] = acc | 0x10000; break; }
        } else {
            acc ^= i + 1;
            o[512 + id.x] = acc;
        }
    }
    o[id.x] = (acc & 0xffff) | (t << 16) | 0x80000000u;
}
