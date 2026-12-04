// section 14 (CAPTURE-G-COMPILER.md): integer division / remainder by constants (the multiply-high forms, op11724) checked on the CPU; out[tid] = a hash of 16 quotients / remainders of x
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint u = id.x * 0x9e3779b1u ^ add; int s = (int)u;
    uint h = u / 16;
    h = h * 31 + u % 16;  h = h * 31 + (uint)(s / 16); h = h * 31 + (uint)(s % 16);
    h = h * 31 + u / 3;   h = h * 31 + u % 3;   h = h * 31 + (uint)(s / 3);  h = h * 31 + (uint)(s % 3);
    h = h * 31 + u / 7;   h = h * 31 + u % 7;   h = h * 31 + (uint)(s / 7);  h = h * 31 + (uint)(s % 7);
    h = h * 31 + u / 14;  h = h * 31 + (uint)(s / -7); h = h * 31 + (uint)(s % -16); h = h * 31 + (uint)(s / 641);
    o[id.x] = h;
}
