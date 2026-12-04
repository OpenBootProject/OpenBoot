// compute test 1: out[tid] = tid + add (add: root CBV / root constant), count threads checked on the CPU
cbuffer C : register(b0) { uint add; uint scale; };
RWStructuredBuffer<uint> o : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    o[id.x] = id.x * scale + add;
}
